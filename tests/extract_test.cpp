// Extracting from an archive (ROADMAP 0.9.0, step 4): run_extract with the engine in this process
// (tests/main.cpp), and Ctrl+C, Ctrl+V and "Extract Here" in the Browser.
#include "nordend/fs/extract.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <fcntl.h>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/xattr.h>
#include <system_error>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>
#include <xkbcommon/xkbcommon-keysyms.h>

#include <doctest/doctest.h>

#include "in_process_lister.hpp"
#include "nordend/archive/archive.hpp"
#include "nordend/core/event_loop.hpp"
#include "nordend/core/worker_pool.hpp"
#include "nordend/formats/archive/archive.hpp"
#include "nordend/fs/archive_folder.hpp"
#include "nordend/fs/directory_watcher.hpp"
#include "nordend/fs/mime.hpp"
#include "nordend/fs/operations.hpp"
#include "nordend/fs/origin.hpp"
#include "nordend/fs/transfer.hpp"
#include "nordend/fs/trash.hpp"
#include "nordend/views/browser.hpp"
#include "temp_dir.hpp"

using nordend::fs::run_extract;
using nordend::fs::TransferCallbacks;
using nordend::fs::TransferKind;
using nordend::fs::TransferResult;
using nordend::test::TempDir;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

namespace {

const fs::path kArchives = fs::path{NORDEND_TEST_DATA} / "archive";

// A ustar member: type '0' file, '1' hard link, '2' symbolic link, '5' folder.
std::string tar_member(std::string_view name, std::string_view data, char type = '0',
                       std::string_view link = {}, unsigned mode = 0644) {
    std::string block(512, '\0');
    std::ranges::copy(name, block.begin());
    const auto octal = [&block](std::size_t at, std::size_t width, std::uint64_t value) {
        std::string text(width - 1, '0');
        for (std::size_t i = width - 1; i-- > 0 && value > 0; value >>= 3U) {
            text[i] = static_cast<char>('0' + (value & 7U));
        }
        std::ranges::copy(text, block.begin() + static_cast<std::ptrdiff_t>(at));
    };
    octal(100, 8, mode);
    octal(124, 12, type == '0' ? data.size() : 0);
    octal(136, 12, 1794744000);
    block[156] = type;
    std::ranges::copy(link, block.begin() + 157);
    std::ranges::copy(std::string_view{"ustar\0"
                                       "00",
                                       8},
                      block.begin() + 257);
    std::ranges::fill(block.begin() + 148, block.begin() + 156, ' ');
    unsigned sum = 0;
    for (const char c : block) {
        sum += static_cast<unsigned char>(c);
    }
    octal(148, 7, sum);
    std::string out = block;
    if (type == '0') {
        out += data;
        out.append((512 - (data.size() % 512)) % 512, '\0');
    }
    return out;
}

std::string tar_end() { return std::string(1024, '\0'); }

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

std::vector<std::string> names_in(const fs::path& folder) {
    std::vector<std::string> names;
    for (const fs::directory_entry& entry : fs::directory_iterator{folder}) {
        names.push_back(entry.path().filename().string());
    }
    std::ranges::sort(names);
    return names;
}

// No staging folder is left behind.
bool no_staging(const fs::path& folder) {
    return std::ranges::none_of(names_in(folder), [](const std::string& name) {
        return name.starts_with(".nordend-extract-");
    });
}

TransferResult extract(const fs::path& source, std::vector<std::string> names,
                       const fs::path& destination, std::string into = {},
                       const TransferCallbacks& callbacks = {}) {
    nordend::fs::forget_archive_trees();
    const nordend::core::CancelToken token;
    return run_extract({.kind = TransferKind::copy,
                        .source = source,
                        .names = std::move(names),
                        .destination = destination,
                        .force_copy = false,
                        .extract_into = std::move(into)},
                       token, callbacks);
}

// Extracted as if destination were on a disk of this type.
TransferResult extract_onto(std::string_view type, const fs::path& source,
                            std::vector<std::string> names, const fs::path& destination,
                            std::string into = {}) {
    nordend::fs::forget_archive_trees();
    struct stat info{};
    REQUIRE(::stat(destination.c_str(), &info) == 0);
    const TempDir elsewhere;
    const fs::path table = elsewhere.path / "mountinfo";
    std::ofstream{table} << std::format("1 0 {}:{} / {} rw - {} source rw\n", major(info.st_dev),
                                        minor(info.st_dev), fs::canonical(destination).string(),
                                        type);
    const nordend::core::CancelToken token;
    return run_extract({.kind = TransferKind::copy,
                        .source = source,
                        .names = std::move(names),
                        .destination = destination,
                        .force_copy = false,
                        .mount_table = table,
                        .extract_into = std::move(into)},
                       token, {});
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

TEST_CASE("extract: a whole zip into a folder named after it, as it was") {
    TempDir dir;
    fs::copy_file(kArchives / "basic.zip", dir.path / "basic.zip");
    fs::create_directories(dir.path / "out");
    const TransferResult result =
        extract(dir.path / "basic.zip", {"a.txt", "città.txt", "docs"}, dir.path / "out", "basic");
    CHECK(result.refused.empty());
    CHECK(result.errors.empty());
    CHECK(result.placed == std::vector<std::string>{"basic"});
    CHECK(result.files_done == 5);
    CHECK(result.bytes_done == 13 + 8 + 12 + 12 + 5120);
    const fs::path out = dir.path / "out" / "basic";
    CHECK(names_in(out) == std::vector<std::string>{"a.txt", "città.txt", "docs"});
    CHECK(read_file(out / "a.txt") == "hello from a\n");
    CHECK(read_file(out / "docs" / "repeat.txt").size() == 5120);
    CHECK(no_staging(dir.path / "out"));
    REQUIRE(result.items.size() == 1);
    CHECK(result.items.front().from == dir.path / "basic.zip");
    CHECK(result.items.front().to == out);

    // Again: the name is taken, it gets "basic 2"; nothing is replaced.
    CHECK(extract(dir.path / "basic.zip", {"a.txt", "docs"}, dir.path / "out", "basic").placed ==
          std::vector<std::string>{"basic 2"});
    // A file from a folder inside, next to one of the same name: "a 2.txt".
    std::ofstream{dir.path / "out" / "b.txt"} << "mine";
    const TransferResult one =
        extract(dir.path / "basic.zip" / "docs", {"b.txt"}, dir.path / "out");
    CHECK(one.placed == std::vector<std::string>{"b 2.txt"});
    CHECK(read_file(dir.path / "out" / "b.txt") == "mine");
    CHECK(read_file(dir.path / "out" / "b 2.txt") == "second file\n");
    CHECK(no_staging(dir.path / "out"));

    // Into a folder reached through a link (a folder on another disk): followed, as a copy is.
    fs::create_directory_symlink(dir.path / "out", dir.path / "linked");
    CHECK(extract(dir.path / "basic.zip", {"a.txt"}, dir.path / "linked").placed ==
          std::vector<std::string>{"a.txt"});
    CHECK(read_file(dir.path / "out" / "a.txt") == "hello from a\n");
}

TEST_CASE("extract: a file opened from an archive is read-only, and goes after a day") {
    const nordend::core::CancelToken token;
    const auto open = [&] {
        nordend::fs::forget_archive_trees();
        return nordend::fs::extract_to_open(kArchives / "basic.zip", {"a.txt"}, token);
    };
    const nordend::fs::ExtractedToOpen untouched = open();
    REQUIRE(untouched.result.items.size() == 1);
    const nordend::fs::ExtractedToOpen saved_beside = open();
    const nordend::fs::ExtractedToOpen edited = open();
    REQUIRE(edited.result.items.size() == 1);
    const fs::path file = edited.result.items.front().to;
    CHECK((fs::status(file).permissions() & fs::perms::owner_write) == fs::perms::none);

    std::this_thread::sleep_for(20ms);  // the clock of file dates moves in steps
    fs::permissions(untouched.result.items.front().to, fs::perms::owner_exec,
                    fs::perm_options::add);  // "Allow and Run"
    std::ofstream{saved_beside.folder / "mine.txt"} << "mine";
    fs::permissions(file, fs::perms::owner_write, fs::perm_options::add);
    std::ofstream{file} << "edited";
    fs::permissions(file, fs::perms::owner_write, fs::perm_options::remove);
    for (const fs::path& folder : {untouched.folder, saved_beside.folder, edited.folder}) {
        fs::last_write_time(folder, fs::file_time_type::clock::now() - 25h);
    }

    const fs::path base = nordend::fs::opened_files_folder();
    const fs::path killed = base / "killed";  // while it was extracting
    const fs::path other = base / "other";
    for (const fs::path& folder : {killed, other}) {
        fs::create_directories(folder / ".nordend-extract-1234abcd" / "docs");
        std::ofstream{folder / ".nordend-extract-1234abcd" / "docs" / "a.txt"} << "a";
    }
    std::ofstream{other / "mine.txt"} << "mine";
    for (const fs::path& folder : {killed, other}) {
        fs::last_write_time(folder, fs::file_time_type::clock::now() - 25h);
    }

    const nordend::fs::ExtractedToOpen next = open();
    CHECK_FALSE(fs::exists(untouched.folder));
    CHECK_FALSE(fs::exists(killed));
    CHECK(read_file(other / "mine.txt") == "mine");
    CHECK(read_file(saved_beside.folder / "mine.txt") == "mine");
    CHECK(read_file(file) == "edited");
    CHECK(fs::exists(next.folder));
}

TEST_CASE("extract: tar.gz, times and modes kept, setuid dropped") {
    TempDir dir;
    fs::copy_file(kArchives / "pax.tar.gz", dir.path / "pax.tar.gz");
    std::string tar = tar_member("run.sh", "#!/bin/sh\n", '0', {}, 04755) +
                      tar_member("secret", "x", '0', {}, 0) + tar_end();
    dir.write("modes.tar", tar);
    const TransferResult gz = extract(dir.path / "pax.tar.gz", {"a.txt", "docs"}, dir.path);
    CHECK(gz.errors.empty());
    CHECK(gz.placed == std::vector<std::string>{"a.txt", "docs"});
    struct stat info{};
    REQUIRE(::stat((dir.path / "a.txt").c_str(), &info) == 0);
    CHECK(info.st_mtim.tv_sec == 1794744000);
    CHECK((info.st_mode & 07777) == 0644);

    // Where no user attribute can be written (Nix's build sandbox), a program loses its execute
    // bits instead of carrying the mark that asks before it runs (#65).
    const bool attributes =
        ::setxattr(dir.path.c_str(), nordend::fs::kOriginAttribute, "t", 1, 0) == 0;
    const TransferResult modes = extract(dir.path / "modes.tar", {"run.sh", "secret"}, dir.path);
    CHECK(modes.errors.empty());
    REQUIRE(::stat((dir.path / "run.sh").c_str(), &info) == 0);
    CHECK((info.st_mode & 07777) == (attributes ? 0755 : 0644));  // no setuid either way
    REQUIRE(::stat((dir.path / "secret").c_str(), &info) == 0);
    CHECK((info.st_mode & 0400) != 0);  // readable by its owner
}

TEST_CASE("extract: a program comes out asking before it runs (#65)") {
    TempDir dir;
    dir.write("tools.tar", tar_member("tool",
                                      "\x7f"
                                      "ELF",
                                      '0', {}, 0755) +
                               tar_member("readme", "hi", '0', {}, 0644) + tar_end());
    const bool attributes =
        ::setxattr(dir.path.c_str(), nordend::fs::kOriginAttribute, "t", 1, 0) == 0;
    fs::create_directories(dir.path / "out");
    TransferResult result = extract(dir.path / "tools.tar", {"tool", "readme"}, dir.path / "out");
    CHECK(result.errors.empty());
    struct stat info{};
    REQUIRE(::stat((dir.path / "out" / "tool").c_str(), &info) == 0);
    CHECK_FALSE(nordend::fs::origin_of(dir.path / "out" / "readme").has_value());
    if (!attributes) {
        // Where the mark cannot be written, the execute bits go instead.
        CHECK((info.st_mode & 0777U) == 0644);
        return;
    }
    CHECK((info.st_mode & 0777U) == 0755);  // a terminal still runs it as packed
    CHECK(nordend::fs::origin_of(dir.path / "out" / "tool") == "nordend:extracted");

    // An archive that came with an origin (a browser's download) passes it on.
    REQUIRE(::setxattr((dir.path / "tools.tar").c_str(), nordend::fs::kOriginAttribute,
                       "https://example.org/tools.tar", 29, 0) == 0);
    fs::remove_all(dir.path / "out");
    fs::create_directories(dir.path / "out");
    result = extract(dir.path / "tools.tar", {"tool"}, dir.path / "out");
    CHECK(result.errors.empty());
    CHECK(nordend::fs::origin_of(dir.path / "out" / "tool") == "https://example.org/tools.tar");
}

TEST_CASE("extract: links stay inside; nothing written goes through one") {
    TempDir dir;
    fs::create_directories(dir.path / "outside");
    std::string tar = tar_member("top/", "", '5') + tar_member("top/a.txt", "inside\n") +
                      tar_member("top/good", "", '2', "a.txt") +
                      tar_member("top/up", "", '2', "../top/a.txt") +
                      tar_member("top/escape", "", '2', "../../outside") +
                      tar_member("top/absolute", "", '2', "/etc/passwd") +
                      tar_member("top/same", "", '1', "top/a.txt") +
                      tar_member("top/lost", "", '1', "nowhere.txt") +
                      // A file "through" a link: written where its name says, never followed.
                      tar_member("top/escape/planted.txt", "no\n") + tar_end();
    dir.write("links.tar", tar);
    fs::create_directories(dir.path / "out");
    const TransferResult result = extract(dir.path / "links.tar", {"top"}, dir.path / "out");
    CHECK(result.placed == std::vector<std::string>{"top"});
    const fs::path top = dir.path / "out" / "top";
    CHECK(fs::is_symlink(top / "good"));
    CHECK(fs::read_symlink(top / "good") == "a.txt");
    // Up and in again is refused too: above the top, "top" may be another folder by then.
    CHECK_FALSE(fs::exists(fs::symlink_status(top / "up")));
    CHECK_FALSE(fs::exists(fs::symlink_status(top / "absolute")));
    CHECK(fs::hard_link_count(top / "a.txt") == 2);
    CHECK(read_file(top / "same") == "inside\n");
    CHECK_FALSE(fs::exists(fs::symlink_status(top / "lost")));
    // The tree makes "escape" a folder (a file under it): no link there, and nothing outside.
    CHECK(fs::is_empty(dir.path / "outside"));
    CHECK(read_file(top / "escape" / "planted.txt") == "no\n");
    const std::vector<std::string>& errors = result.errors;
    CHECK(std::ranges::any_of(errors, [](const std::string& error) {
        return error == "top/absolute: a link leading outside, left out";
    }));
    CHECK(std::ranges::any_of(errors, [](const std::string& error) {
        return error == "top/lost: a link to a file not extracted, left out";
    }));
    CHECK(no_staging(dir.path / "out"));
}

TEST_CASE("extract: a link that leads outside through another link is left out") {
    TempDir dir;
    fs::create_directories(dir.path / "outside");
    dir.write("outside/secret", "secret\n");
    // "s" is top itself, so "s/s/../.." climbs two folders above top, as a text cannot tell.
    std::string tar = tar_member("top/", "", '5') + tar_member("top/sub/", "", '5') +
                      tar_member("top/sub/file", "inside\n") + tar_member("top/s", "", '2', ".") +
                      tar_member("top/t", "", '2', "s/s/../../outside/secret") +
                      tar_member("top/through", "", '2', "t") +
                      // Through a linked folder to a file in the archive: kept.
                      tar_member("top/a", "", '2', "sub") + tar_member("top/b", "", '2', "a/file") +
                      tar_member("top/dangling", "", '2', "missing.txt") + tar_end();
    dir.write("links.tar", tar);
    fs::create_directories(dir.path / "out");
    const TransferResult result = extract(dir.path / "links.tar", {"top"}, dir.path / "out");
    CHECK(result.placed == std::vector<std::string>{"top"});
    const fs::path top = dir.path / "out" / "top";
    CHECK_FALSE(fs::exists(fs::symlink_status(top / "t")));
    CHECK_FALSE(fs::exists(fs::symlink_status(top / "through")));
    CHECK(fs::read_symlink(top / "s") == ".");
    CHECK(fs::read_symlink(top / "a") == "sub");
    CHECK(read_file(top / "b") == "inside\n");
    CHECK_FALSE(fs::exists(fs::symlink_status(top / "dangling")));
    const std::vector<std::string>& errors = result.errors;
    CHECK(std::ranges::count(errors, "top/t: a link leading outside, left out") == 1);
    CHECK(std::ranges::count(errors, "top/through: a link leading outside, left out") == 1);
    CHECK(std::ranges::count(errors, "top/dangling: a link to nothing extracted, left out") == 1);
    CHECK(errors.size() == 3);
    CHECK(no_staging(dir.path / "out"));

    // Links that are top items themselves: followed beneath what is extracted.
    std::string tops = tar_member("s", "", '2', ".") +
                       tar_member("x", "", '2', "s/s/s/../../outside/secret") + tar_end();
    dir.write("tops.tar", tops);
    fs::create_directories(dir.path / "out2");
    const TransferResult second = extract(dir.path / "tops.tar", {"s", "x"}, dir.path / "out2");
    CHECK(second.placed == std::vector<std::string>{"s"});
    CHECK_FALSE(fs::exists(fs::symlink_status(dir.path / "out2" / "x")));
    CHECK(second.errors == std::vector<std::string>{"x: a link leading outside, left out"});
    CHECK(no_staging(dir.path / "out2"));
}

TEST_CASE("extract: encrypted entries are said and left out") {
    TempDir dir;
    fs::copy_file(kArchives / "aes.zip", dir.path / "aes.zip");
    fs::create_directories(dir.path / "out");
    const TransferResult result = extract(dir.path / "aes.zip", {"a.txt"}, dir.path / "out");
    CHECK(result.placed.empty());
    CHECK(result.errors == std::vector<std::string>{"a.txt: encrypted, left out"});
    CHECK(names_in(dir.path / "out").empty());
}

TEST_CASE("extract: refused into an archive, or when not in one; a question can stop it") {
    TempDir dir;
    fs::copy_file(kArchives / "basic.zip", dir.path / "basic.zip");
    CHECK(extract(dir.path / "basic.zip", {"a.txt"}, dir.path / "basic.zip" / "docs").refused ==
          "Nothing inside an archive can be changed");
    fs::create_directories(dir.path / "plain");
    CHECK(extract(dir.path / "plain", {"x"}, dir.path).refused == "Not inside an archive");

    // Cancelled before it starts: nothing published, nothing left behind.
    fs::create_directories(dir.path / "out");
    nordend::core::CancelToken token;
    token.cancel();
    const TransferResult stopped = run_extract({.kind = TransferKind::copy,
                                                .source = dir.path / "basic.zip",
                                                .names = {"a.txt", "docs"},
                                                .destination = dir.path / "out",
                                                .force_copy = false},
                                               token, {});
    CHECK(stopped.cancelled);
    CHECK(names_in(dir.path / "out").empty());
}

TEST_CASE("extract: Ctrl+C inside an archive, Ctrl+V outside; Extract Here") {
    TempDir dir;
    fs::copy_file(kArchives / "basic.zip", dir.path / "basic.zip");
    fs::copy_file(kArchives / "notes.txt.gz", dir.path / "notes.txt.gz");
    fs::create_directories(dir.path / "out");
    nordend::fs::forget_archive_trees();
    nordend::core::EventLoop loop;
    nordend::core::WorkerPool pool{loop, 2};
    nordend::fs::DirectoryWatcher watcher{loop};
    nordend::views::Browser browser{loop,    pool,
                                    watcher, nordend::fs::MimeDatabase::load(),
                                    [] {},   [](nordend::ui::CursorShape /*shape*/) {}};
    browser.set_home_trash(dir.path / "Trash");
    const auto settle = [&] { return run_until(loop, [&] { return !browser.loading(); }); };
    const auto press = [&](xkb_keysym_t keysym, nordend::ui::Modifiers modifiers = {}) {
        nordend::ui::KeyEvent event;
        event.keysym = keysym;
        event.modifiers = modifiers;
        browser.key(event, nordend::views::Browser::Clock::now());
    };

    browser.go_to(dir.path / "basic.zip", "docs");
    REQUIRE(settle());
    press(XKB_KEY_c, {.ctrl = true});
    browser.go_to(dir.path / "out", "");
    REQUIRE(settle());
    press(XKB_KEY_v, {.ctrl = true});
    REQUIRE(run_until(loop, [&] { return fs::exists(dir.path / "out" / "docs" / "b.txt"); }));
    REQUIRE(run_until(loop, [&] { return !browser.status_bar().transfer(); }));
    CHECK(browser.status_bar().message() == "Extracted 3 files (5.1 kB)");
    CHECK(read_file(dir.path / "out" / "docs" / "b.txt") == "second file\n");

    // Extract Here: several items into a folder named after the archive; one item as it is.
    browser.extract_here(dir.path / "basic.zip");
    REQUIRE(run_until(loop, [&] {
        return fs::exists(dir.path / "basic" / "a.txt") && !browser.status_bar().transfer();
    }));
    CHECK(names_in(dir.path / "basic") == std::vector<std::string>{"a.txt", "città.txt", "docs"});
    browser.extract_here(dir.path / "notes.txt.gz");
    REQUIRE(run_until(loop, [&] {
        return fs::exists(dir.path / "notes.txt") && !browser.status_bar().transfer();
    }));
    CHECK(read_file(dir.path / "notes.txt") == "just one file\n");
}

TEST_CASE("extract: Extract Here on several archives, collisions, errors and menu") {
    TempDir dir;
    nordend::fs::forget_archive_trees();
    nordend::core::EventLoop loop;
    nordend::core::WorkerPool pool{loop, 2};
    nordend::fs::DirectoryWatcher watcher{loop};
    nordend::views::Browser browser{loop,    pool,
                                    watcher, nordend::fs::MimeDatabase::load(),
                                    [] {},   [](nordend::ui::CursorShape /*shape*/) {}};
    browser.set_home_trash(dir.path / "Trash");
    const auto idle = [&] {
        return run_until(loop,
                         [&] { return !browser.loading() && browser.transfers_pending() == 0; });
    };
    const auto press = [&](xkb_keysym_t keysym, nordend::ui::Modifiers modifiers = {}) {
        nordend::ui::KeyEvent event;
        event.keysym = keysym;
        event.modifiers = modifiers;
        browser.key(event, nordend::views::Browser::Clock::now());
    };

    SUBCASE("two archives: single-entry and multi-entry, one Ctrl+Z undoes both") {
        const fs::path work = dir.path / "two";
        fs::create_directories(work);
        fs::copy_file(kArchives / "basic.zip", work / "basic.zip");
        fs::copy_file(kArchives / "notes.txt.gz", work / "notes.txt.gz");

        browser.extract_here({work / "basic.zip", work / "notes.txt.gz"});
        REQUIRE(idle());
        CHECK(names_in(work / "basic") == std::vector<std::string>{"a.txt", "città.txt", "docs"});
        CHECK(read_file(work / "notes.txt") == "just one file\n");

        press(XKB_KEY_z, {.ctrl = true});
        REQUIRE(idle());
        CHECK_FALSE(fs::exists(work / "basic"));
        CHECK_FALSE(fs::exists(work / "notes.txt"));
        CHECK(fs::exists(work / "basic.zip"));
        CHECK(fs::exists(work / "notes.txt.gz"));
    }

    SUBCASE("a.zip and a.tar.gz: separate folders, nothing overwritten") {
        const fs::path work = dir.path / "same_stem";
        fs::create_directories(work);
        fs::copy_file(kArchives / "basic.zip", work / "a.zip");
        fs::copy_file(kArchives / "pax.tar.gz", work / "a.tar.gz");

        browser.extract_here({work / "a.zip", work / "a.tar.gz"});
        REQUIRE(idle());
        CHECK(names_in(work / "a") == std::vector<std::string>{"a.txt", "città.txt", "docs"});
        CHECK(names_in(work / "a 2") ==
              std::vector<std::string>{"a.txt", "città.txt", "docs", "link-to-a"});
        CHECK(fs::exists(work / "a.zip"));
        CHECK(fs::exists(work / "a.tar.gz"));
    }

    SUBCASE("damaged archive in the middle: others extract, error visible at the end") {
        const fs::path work = dir.path / "damaged";
        fs::create_directories(work);
        fs::copy_file(kArchives / "basic.zip", work / "basic.zip");
        dir.write("damaged/broken.zip", "not a zip archive");
        fs::copy_file(kArchives / "notes.txt.gz", work / "notes.txt.gz");

        std::vector<nordend::views::Browser::OperationsDone> reported;
        browser.set_operations_done_handler(
            [&](const nordend::views::Browser::OperationsDone& done) { reported.push_back(done); });

        browser.extract_here({work / "basic.zip", work / "broken.zip", work / "notes.txt.gz"});
        REQUIRE(idle());
        CHECK(names_in(work / "basic") == std::vector<std::string>{"a.txt", "città.txt", "docs"});
        CHECK(read_file(work / "notes.txt") == "just one file\n");
        CHECK(browser.status_bar().message().contains("broken.zip"));
        REQUIRE(reported.size() == 1);
        CHECK(reported.front().problems);
        const auto& recent = browser.operations_panel().snapshot().recent;
        CHECK(std::ranges::any_of(recent, [](const nordend::views::FinishedOperation& item) {
            return item.error && item.title.contains("broken.zip");
        }));

        // An empty archive in the middle does not stop the rest either.
        const fs::path empty_work = dir.path / "empty";
        fs::create_directories(empty_work);
        dir.write("empty/empty.tar", tar_end());
        fs::copy_file(kArchives / "notes.txt.gz", empty_work / "notes.txt.gz");
        browser.extract_here({empty_work / "empty.tar", empty_work / "notes.txt.gz"});
        REQUIRE(idle());
        CHECK(read_file(empty_work / "notes.txt") == "just one file\n");
        CHECK(browser.status_bar().message().contains("empty.tar"));
    }

    SUBCASE("context menu: shown for all archives, omitted for mixed selection") {
        const fs::path work = dir.path / "menu";
        fs::create_directories(work);
        fs::copy_file(kArchives / "basic.zip", work / "basic.zip");
        fs::copy_file(kArchives / "notes.txt.gz", work / "notes.txt.gz");
        dir.write("menu/plain.txt", "hello");
        fs::create_directories(work / "dir.zip");

        browser.open(work);
        browser.set_mode(nordend::views::Browser::Mode::details);
        REQUIRE(run_until(loop, [&] {
            return browser.details().folder() && browser.details().folder()->path() == work &&
                   !browser.details().folder()->model().loading() && !browser.loading();
        }));
        const auto select = [&](const std::vector<std::string>& names) {
            const auto folder = browser.details().folder();
            REQUIRE(folder != nullptr);
            folder->set_cursor(std::nullopt);
            for (const std::string& name : names) {
                const auto& entries = folder->entries();
                const auto it = std::ranges::find(entries, name, &nordend::fs::Entry::name);
                REQUIRE(it != entries.end());
                folder->set_cursor(static_cast<std::size_t>(it - entries.begin()),
                                   nordend::views::SelectMode::toggle);
            }
        };
        const auto has_extract = [&] {
            browser.open_menu_from_keyboard();
            REQUIRE(browser.context_menu().is_open());
            const bool found = std::ranges::any_of(
                browser.context_menu().items(),
                [](const nordend::views::MenuItem& item) { return item.id == "extract"; });
            browser.context_menu().close();
            return found;
        };

        select({"basic.zip", "notes.txt.gz"});
        CHECK(has_extract());

        select({"basic.zip", "plain.txt"});
        CHECK_FALSE(has_extract());

        select({"basic.zip", "dir.zip"});
        CHECK_FALSE(has_extract());
    }

    SUBCASE("truncated archive between good ones: final message names the archive") {
        const fs::path work = dir.path / "truncated";
        fs::create_directories(work);
        fs::copy_file(kArchives / "basic.zip", work / "basic.zip");
        std::string cut =
            tar_member("ok.txt", "hello") + tar_member("half.txt", std::string(1024, 'x'));
        cut.resize(cut.size() - 500);
        dir.write("truncated/cut.tar", cut);
        fs::copy_file(kArchives / "notes.txt.gz", work / "notes.txt.gz");

        browser.extract_here({work / "basic.zip", work / "cut.tar", work / "notes.txt.gz"});
        REQUIRE(idle());
        CHECK(names_in(work / "basic") == std::vector<std::string>{"a.txt", "città.txt", "docs"});
        CHECK(read_file(work / "ok.txt") == "hello");
        CHECK(read_file(work / "notes.txt") == "just one file\n");
        CHECK(browser.status_bar().message().starts_with("cut.tar:"));
    }

    SUBCASE("pasting from two folders keeps the last transfer's message") {
        const fs::path real_first = dir.path / "paste_real_a";
        const fs::path first = dir.path / "paste_a";
        const fs::path second = dir.path / "paste_b";
        const fs::path dest = dir.path / "paste_dest";
        fs::create_directories(real_first);
        fs::create_directory_symlink(real_first, first);  // separate request in by_disk()
        fs::create_directories(second);
        fs::create_directories(dest);
        dir.write("paste_b/good.txt", "hello");

        const std::vector<fs::path> paths{first / "missing.txt", second / "good.txt"};
        const std::string uris = nordend::views::uri_list(paths);
        browser.set_system_clipboard({
            .offer = [](std::vector<nordend::views::SystemClipboard::Format>) {},
            .clear = [] {},
            .owned = [] { return false; },
            .generation = [] { return std::uint64_t{1}; },
            .types = [] { return std::vector<std::string>{"text/uri-list"}; },
            .read = [uris](std::string /*type*/,
                           nordend::views::SystemClipboard::Done done) { done(uris); },
        });

        browser.open(dest);
        browser.set_mode(nordend::views::Browser::Mode::details);
        REQUIRE(run_until(loop, [&] {
            return browser.details().folder() && browser.details().folder()->path() == dest &&
                   !browser.details().folder()->model().loading() && !browser.loading();
        }));
        browser.paste();
        REQUIRE(idle());
        CHECK(read_file(dest / "good.txt") == "hello");
        CHECK(browser.operations_panel().snapshot().recent.size() == 2);
        CHECK(browser.status_bar().message() == "Copied 1 file (5 bytes)");
    }

    SUBCASE("12 good and 2 unreadable archives: both failures stay in operations panel") {
        const fs::path work = dir.path / "many";
        fs::create_directories(work);
        std::vector<fs::path> archives;
        dir.write("many/bad1.zip", "not a zip archive");
        archives.push_back(work / "bad1.zip");
        for (int i = 0; i < 12; ++i) {
            const fs::path tar = work / std::format("ok{:02}.tar", i);
            dir.write(std::format("many/ok{:02}.tar", i),
                      tar_member(std::format("f{:02}.txt", i), "x") + tar_end());
            archives.push_back(tar);
        }
        dir.write("many/bad2.zip", "also broken");
        archives.push_back(work / "bad2.zip");

        browser.extract_here(std::move(archives));
        REQUIRE(idle());
        const auto& recent = browser.operations_panel().snapshot().recent;
        CHECK(std::ranges::any_of(recent, [](const nordend::views::FinishedOperation& item) {
            return item.error && item.title.contains("bad1.zip");
        }));
        CHECK(std::ranges::any_of(recent, [](const nordend::views::FinishedOperation& item) {
            return item.error && item.title.contains("bad2.zip");
        }));
    }

    struct ArchiveHooksGuard {
        static nordend::archive::Read default_read(const fs::path& path,
                                                   nordend::archive::Format format,
                                                   const nordend::archive::Entry& entry, int out_fd,
                                                   std::uint64_t max_bytes) {
            const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
            if (fd < 0) {
                return {.failure = nordend::archive::Failure::unreadable,
                        .detail = "it could not be opened",
                        .bytes = 0};
            }
            nordend::archive::Read read =
                nordend::formats::archive::read_entry(fd, format, entry, out_fd, max_bytes);
            ::close(fd);
            return read;
        }

        ArchiveHooksGuard() = default;

        ~ArchiveHooksGuard() {
            nordend::archive::set_lister(list_in_process);
            nordend::archive::set_entry_reader(default_read);
        }

        ArchiveHooksGuard(const ArchiveHooksGuard&) = delete;
        ArchiveHooksGuard& operator=(const ArchiveHooksGuard&) = delete;
    };

    SUBCASE("three archives: all results selected; user selection made in flight stays") {
        const fs::path work = dir.path / "select_all";
        fs::create_directories(work);
        fs::copy_file(kArchives / "basic.zip", work / "a.zip");
        fs::copy_file(kArchives / "pax.tar.gz", work / "b.tar.gz");
        fs::copy_file(kArchives / "notes.txt.gz", work / "notes.txt.gz");
        dir.write("select_all/keep.txt", "keep");

        browser.open(work);
        browser.set_mode(nordend::views::Browser::Mode::details);
        REQUIRE(run_until(loop, [&] {
            return browser.details().folder() && browser.details().folder()->path() == work &&
                   !browser.details().folder()->model().loading() && !browser.loading();
        }));
        const auto folder = browser.details().folder();
        REQUIRE(folder != nullptr);

        browser.extract_here({work / "a.zip", work / "b.tar.gz", work / "notes.txt.gz"});
        REQUIRE(idle());
        REQUIRE(run_until(loop, [&] {
            return folder->selected_names() == std::vector<std::string>{"a", "b", "notes.txt"};
        }));

        // User picks something while extraction runs: that selection stays.
        const fs::path work2 = dir.path / "select_kept";
        fs::create_directories(work2);
        fs::copy_file(kArchives / "basic.zip", work2 / "a.zip");
        fs::copy_file(kArchives / "pax.tar.gz", work2 / "b.tar.gz");
        fs::copy_file(kArchives / "notes.txt.gz", work2 / "notes.txt.gz");
        dir.write("select_kept/keep.txt", "keep");

        browser.open(work2);
        REQUIRE(run_until(loop, [&] {
            return browser.details().folder() && browser.details().folder()->path() == work2 &&
                   !browser.details().folder()->model().loading() && !browser.loading();
        }));
        const auto folder2 = browser.details().folder();
        REQUIRE(folder2 != nullptr);

        std::mutex mutex;
        std::condition_variable cv;
        bool entered = false;
        bool release = false;
        const ArchiveHooksGuard guard;
        nordend::archive::set_lister([&](const fs::path& archive,
                                         const nordend::archive::Limits& limits,
                                         const nordend::archive::Stopped& stopped) {
            if (archive == work2 / "a.zip") {
                std::unique_lock lock{mutex};
                entered = true;
                cv.wait(lock, [&] { return release || (stopped && stopped()); });
            }
            return list_in_process(archive, limits, stopped);
        });

        browser.extract_here({work2 / "a.zip", work2 / "b.tar.gz", work2 / "notes.txt.gz"});
        REQUIRE(run_until(loop, [&] {
            const std::scoped_lock lock{mutex};
            return entered;
        }));
        folder2->select_name("keep.txt");
        {
            const std::scoped_lock lock{mutex};
            release = true;
        }
        cv.notify_all();
        REQUIRE(idle());
        REQUIRE(run_until(loop, [&] {
            const auto& entries = folder2->entries();
            return std::ranges::any_of(
                entries, [](const nordend::fs::Entry& e) { return e.name == "notes.txt"; });
        }));
        CHECK(folder2->selected_names() == std::vector<std::string>{"keep.txt"});
    }

    SUBCASE("stopping during the second of three archives keeps the first and undoes it") {
        const fs::path work = dir.path / "stop_second";
        fs::create_directories(work);
        fs::copy_file(kArchives / "basic.zip", work / "a.zip");
        dir.write("stop_second/second.tar",
                  tar_member("one.txt", "1") + tar_member("two.txt", "2") + tar_end());
        fs::copy_file(kArchives / "notes.txt.gz", work / "notes.txt.gz");

        std::mutex mutex;
        std::condition_variable cv;
        bool reading_second = false;
        bool release = false;
        const ArchiveHooksGuard guard;
        nordend::archive::set_entry_reader(
            [&](const fs::path& path, nordend::archive::Format format,
                const nordend::archive::Entry& entry, int out_fd, std::uint64_t max_bytes) {
                if (path == work / "second.tar") {
                    std::unique_lock lock{mutex};
                    reading_second = true;
                    cv.wait(lock, [&] { return release; });
                }
                return ArchiveHooksGuard::default_read(path, format, entry, out_fd, max_bytes);
            });

        browser.extract_here({work / "a.zip", work / "second.tar", work / "notes.txt.gz"});
        REQUIRE(run_until(loop, [&] {
            const std::scoped_lock lock{mutex};
            return reading_second;
        }));
        press(XKB_KEY_Escape, {.shift = true});
        {
            const std::scoped_lock lock{mutex};
            release = true;
        }
        cv.notify_all();
        REQUIRE(idle());

        CHECK(names_in(work / "a") == std::vector<std::string>{"a.txt", "città.txt", "docs"});
        CHECK_FALSE(fs::exists(work / "second"));
        CHECK_FALSE(fs::exists(work / "notes.txt"));
        CHECK(no_staging(work));
        CHECK(browser.status_bar().message() == "Stopped: 1 of 3 archives extracted");

        press(XKB_KEY_z, {.ctrl = true});
        REQUIRE(idle());
        CHECK_FALSE(fs::exists(work / "a"));
        CHECK(fs::exists(work / "a.zip"));
        CHECK(fs::exists(work / "second.tar"));
        CHECK(fs::exists(work / "notes.txt.gz"));
    }

    SUBCASE("stopping while listing extracts nothing and never starts the next archive") {
        const fs::path work = dir.path / "stop_list";
        fs::create_directories(work);
        dir.write("stop_list/first.tar", tar_member("f1.txt", "1") + tar_end());
        dir.write("stop_list/second.tar", tar_member("f2.txt", "2") + tar_end());

        std::mutex mutex;
        std::condition_variable cv;
        bool listing_first = false;
        bool second_listed = false;
        bool release = false;
        bool saw_stopped = false;
        const ArchiveHooksGuard guard;
        nordend::archive::set_lister([&](const fs::path& archive,
                                         const nordend::archive::Limits& limits,
                                         const nordend::archive::Stopped& stopped) {
            if (archive == work / "second.tar") {
                const std::scoped_lock lock{mutex};
                second_listed = true;
            }
            if (archive == work / "first.tar") {
                std::unique_lock lock{mutex};
                listing_first = true;
                cv.wait(lock, [&] { return release || (stopped && stopped()); });
                saw_stopped = stopped && stopped();
                return nordend::archive::Listing{.format = nordend::archive::Format::unknown,
                                                 .failure = nordend::archive::Failure::unreadable,
                                                 .detail = "stopped",
                                                 .entries = {}};
            }
            return list_in_process(archive, limits, stopped);
        });

        browser.extract_here({work / "first.tar", work / "second.tar"});
        REQUIRE(browser.status_bar().transfer().has_value());
        CHECK(browser.transfers_pending() == 2);
        REQUIRE(run_until(loop, [&] {
            const std::scoped_lock lock{mutex};
            return listing_first;
        }));
        press(XKB_KEY_Escape, {.shift = true});
        {
            const std::scoped_lock lock{mutex};
            release = true;
        }
        cv.notify_all();
        REQUIRE(idle());

        CHECK(saw_stopped);
        CHECK_FALSE(second_listed);
        CHECK_FALSE(fs::exists(work / "f1.txt"));
        CHECK_FALSE(fs::exists(work / "f2.txt"));
        CHECK(browser.status_bar().message() == "Stopped: nothing extracted");
    }

    SUBCASE("user operation queued during extraction still finishes when extraction stops") {
        const fs::path work = dir.path / "stop_keep_user";
        const fs::path src = dir.path / "user_src";
        const fs::path dst = dir.path / "user_dst";
        fs::create_directories(work);
        fs::create_directories(src);
        fs::create_directories(dst);
        dir.write("stop_keep_user/first.tar",
                  tar_member("a.txt", "1") + tar_member("b.txt", "2") + tar_end());
        dir.write("stop_keep_user/second.tar", tar_member("c.txt", "3") + tar_end());
        dir.write("user_src/keep.txt", "mine");

        const std::vector<fs::path> copy_paths{src / "keep.txt"};
        const std::string uris = nordend::views::uri_list(copy_paths);
        browser.set_system_clipboard({
            .offer = [](std::vector<nordend::views::SystemClipboard::Format>) {},
            .clear = [] {},
            .owned = [] { return false; },
            .generation = [] { return std::uint64_t{1}; },
            .types = [] { return std::vector<std::string>{"text/uri-list"}; },
            .read = [uris](std::string /*type*/,
                           nordend::views::SystemClipboard::Done done) { done(uris); },
        });
        browser.open(dst);
        browser.set_mode(nordend::views::Browser::Mode::details);
        REQUIRE(run_until(loop, [&] {
            return browser.details().folder() && browser.details().folder()->path() == dst &&
                   !browser.details().folder()->model().loading() && !browser.loading();
        }));

        std::mutex mutex;
        std::condition_variable cv;
        bool reading_first = false;
        bool release = false;
        const ArchiveHooksGuard guard;
        nordend::archive::set_entry_reader(
            [&](const fs::path& path, nordend::archive::Format format,
                const nordend::archive::Entry& entry, int out_fd, std::uint64_t max_bytes) {
                if (path == work / "first.tar") {
                    std::unique_lock lock{mutex};
                    reading_first = true;
                    cv.wait(lock, [&] { return release; });
                }
                return ArchiveHooksGuard::default_read(path, format, entry, out_fd, max_bytes);
            });

        browser.extract_here({work / "first.tar", work / "second.tar"});
        REQUIRE(run_until(loop, [&] {
            const std::scoped_lock lock{mutex};
            return reading_first;
        }));
        browser.paste();
        REQUIRE(run_until(loop, [&] { return browser.transfers_pending() == 3; }));
        browser.cancel_transfer();
        {
            const std::scoped_lock lock{mutex};
            release = true;
        }
        cv.notify_all();
        REQUIRE(idle());

        CHECK_FALSE(fs::exists(work / "first"));
        CHECK_FALSE(fs::exists(work / "c.txt"));
        CHECK(read_file(dst / "keep.txt") == "mine");
    }

    SUBCASE("extraction error at start + 12 good: error stays in panel and counts archives") {
        const fs::path work = dir.path / "extract_err_many";
        fs::create_directories(work);
        std::vector<fs::path> archives;
        // Two bad links in one archive produce two error lines but count as one archive.
        dir.write("extract_err_many/bad_extract.tar",
                  tar_member("top/", "", '5') + tar_member("top/a.txt", "ok") +
                      tar_member("top/bad1", "", '2', "/etc/passwd") +
                      tar_member("top/bad2", "", '2', "/etc/hosts") + tar_end());
        archives.push_back(work / "bad_extract.tar");
        dir.write("extract_err_many/bad_list.zip", "not a zip");
        archives.push_back(work / "bad_list.zip");
        for (int i = 0; i < 12; ++i) {
            const fs::path tar = work / std::format("ok{:02}.tar", i);
            dir.write(std::format("extract_err_many/ok{:02}.tar", i),
                      tar_member(std::format("f{:02}.txt", i), "x") + tar_end());
            archives.push_back(tar);
        }

        browser.extract_here(std::move(archives));
        REQUIRE(idle());
        CHECK(browser.status_bar().message().starts_with("bad_extract.tar:"));
        CHECK(browser.status_bar().message().ends_with(" and 1 more"));
        const auto& recent = browser.operations_panel().snapshot().recent;
        CHECK(std::ranges::any_of(recent, [](const nordend::views::FinishedOperation& item) {
            return item.error && item.title == "Extracting “bad_extract.tar”";
        }));
        CHECK(std::ranges::any_of(recent, [](const nordend::views::FinishedOperation& item) {
            return item.error && item.title == "Extracting “bad_list.zip”";
        }));
    }

    SUBCASE("archive modified before its turn extracts its new contents") {
        const fs::path work = dir.path / "modified";
        fs::create_directories(work);
        dir.write("modified/first.tar", tar_member("a.txt", "first") + tar_end());
        dir.write("modified/second.tar", tar_member("old.txt", "old") + tar_end());

        bool replaced = false;
        const ArchiveHooksGuard guard;
        nordend::archive::set_entry_reader(
            [&](const fs::path& path, nordend::archive::Format format,
                const nordend::archive::Entry& entry, int out_fd, std::uint64_t max_bytes) {
                if (path == work / "first.tar" && !replaced) {
                    replaced = true;
                    dir.write("modified/second.tar", tar_member("new1.txt", "one") +
                                                         tar_member("new2.txt", "two") + tar_end());
                }
                return ArchiveHooksGuard::default_read(path, format, entry, out_fd, max_bytes);
            });

        browser.extract_here({work / "first.tar", work / "second.tar"});
        REQUIRE(idle());
        CHECK(read_file(work / "a.txt") == "first");
        CHECK_FALSE(fs::exists(work / "old.txt"));
        CHECK(names_in(work / "second") == std::vector<std::string>{"new1.txt", "new2.txt"});
    }

    SUBCASE("destroying Browser while listing the second archive cancels cleanly") {
        const fs::path work = dir.path / "destroy_second";
        fs::create_directories(work);
        dir.write("destroy_second/first.tar", tar_member("a.txt", "first") + tar_end());
        dir.write("destroy_second/second.tar", tar_member("b.txt", "second") + tar_end());

        std::mutex mutex;
        std::condition_variable cv;
        std::atomic<bool> listing_second{false};
        std::atomic<bool> lister_exited{false};
        const ArchiveHooksGuard guard;
        nordend::archive::set_lister([&](const fs::path& archive,
                                         const nordend::archive::Limits& limits,
                                         const nordend::archive::Stopped& stopped) {
            if (archive == work / "second.tar") {
                listing_second.store(true);
                std::unique_lock lock{mutex};
                while (!(stopped && stopped())) {
                    cv.wait_for(lock, 1ms);
                }
                lister_exited.store(true);
                return nordend::archive::Listing{.format = nordend::archive::Format::unknown,
                                                 .failure = nordend::archive::Failure::unreadable,
                                                 .detail = "stopped",
                                                 .entries = {}};
            }
            return list_in_process(archive, limits, stopped);
        });

        {
            nordend::views::Browser doomed{loop,    pool,
                                           watcher, nordend::fs::MimeDatabase::load(),
                                           [] {},   [](nordend::ui::CursorShape /*shape*/) {}};
            doomed.set_home_trash(dir.path / "Trash");
            doomed.extract_here({work / "first.tar", work / "second.tar"});
            REQUIRE(run_until(loop, [&] { return listing_second.load(); }));
        }
        REQUIRE(run_until(loop, [&] { return lister_exited.load(); }));
        CHECK(read_file(work / "a.txt") == "first");
        CHECK_FALSE(fs::exists(work / "b.txt"));
    }

    SUBCASE("series starting with an unreadable archive does not inherit idle gap time") {
        const fs::path work = dir.path / "timing";
        fs::create_directories(work);
        fs::copy_file(kArchives / "notes.txt.gz", work / "first.txt.gz");
        dir.write("timing/broken.zip", "not a zip archive");
        fs::copy_file(kArchives / "notes.txt.gz", work / "second.txt.gz");

        std::vector<nordend::views::Browser::OperationsDone> reported;
        browser.set_operations_done_handler(
            [&](const nordend::views::Browser::OperationsDone& done) { reported.push_back(done); });

        browser.extract_here(work / "first.txt.gz");
        REQUIRE(idle());
        REQUIRE(reported.size() == 1);

        std::this_thread::sleep_for(20ms);

        const auto before = std::chrono::steady_clock::now();
        browser.extract_here({work / "broken.zip", work / "second.txt.gz"});
        REQUIRE(idle());
        const auto elapsed = std::chrono::steady_clock::now() - before;
        REQUIRE(reported.size() == 2);
        CHECK(reported.back().problems);
        CHECK(reported.back().time <= elapsed);
    }

    SUBCASE("series summary sums all archives and reports partial extraction after refusal") {
        const fs::path totals = dir.path / "totals";
        const fs::path single = dir.path / "single_msg";
        const fs::path refused = dir.path / "refused_series";
        const fs::path single_big = dir.path / "single_big";
        fs::create_directories(totals);
        fs::create_directories(single);
        fs::create_directories(refused);
        fs::create_directories(single_big);
        dir.write("totals/p.tar", tar_member("p.txt", "1") + tar_end());
        dir.write("totals/q.tar", tar_member("q.txt", "2") + tar_end());
        dir.write("single_msg/p.tar", tar_member("p.txt", "1") + tar_end());
        dir.write("refused_series/p.tar", tar_member("p.txt", "1") + tar_end());
        dir.write("refused_series/big.tar", tar_member("big.bin", "1") + tar_end());
        dir.write("single_big/big.tar", tar_member("big.bin", "1") + tar_end());

        browser.extract_here({totals / "p.tar", totals / "q.tar"});
        REQUIRE(idle());
        CHECK(browser.status_bar().message() == "Extracted 2 files (2 bytes)");

        browser.extract_here(single / "p.tar");
        REQUIRE(idle());
        CHECK(browser.status_bar().message() == "Extracted 1 file (1 byte)");

        const ArchiveHooksGuard guard;
        nordend::archive::set_lister([&](const fs::path& archive,
                                         const nordend::archive::Limits& limits,
                                         const nordend::archive::Stopped& stopped) {
            nordend::archive::Listing listing = list_in_process(archive, limits, stopped);
            if (archive.filename() == "big.tar" && !listing.entries.empty()) {
                listing.entries.front().size = std::uint64_t{1200} << 20;
            }
            return listing;
        });

        browser.extract_here({refused / "p.tar", refused / "big.tar"});
        REQUIRE(run_until(loop, [&] { return browser.confirm_dialog().is_open(); }));
        press(XKB_KEY_Escape);
        REQUIRE(idle());
        CHECK(fs::exists(refused / "p.txt"));
        CHECK_FALSE(fs::exists(refused / "big.bin"));
        CHECK(browser.status_bar().message() == "Stopped: 1 of 2 archives extracted");

        browser.extract_here(single_big / "big.tar");
        REQUIRE(run_until(loop, [&] { return browser.confirm_dialog().is_open(); }));
        press(XKB_KEY_Escape);
        REQUIRE(idle());
        CHECK_FALSE(fs::exists(single_big / "big.bin"));
        CHECK(browser.status_bar().message() == "Stopped: nothing extracted");
    }

    SUBCASE("unsafe names left out are warned on Extract Here, not on Ctrl+C and Ctrl+V") {
        const fs::path work = dir.path / "a" / "b" / "work";
        const fs::path series_work = dir.path / "a" / "b" / "series";
        const fs::path copy_out = dir.path / "a" / "b" / "copy_out";
        fs::create_directories(work);
        fs::create_directories(series_work);
        fs::create_directories(copy_out);
        const std::string mix = tar_member("dobry.txt", "ok") + tar_member("../../out.txt", "bad") +
                                tar_member("/tmp/out.txt", "abs") + tar_end();
        dir.write("a/b/work/mix.tar", mix);
        dir.write("a/b/series/ok.tar", tar_member("ok.txt", "1") + tar_end());
        dir.write("a/b/series/mix.tar", mix);

        browser.extract_here(work / "mix.tar");
        REQUIRE(idle());
        CHECK(read_file(work / "mix" / "dobry.txt") == "ok");
        CHECK(read_file(work / "mix" / "tmp" / "out.txt") == "abs");
        CHECK_FALSE(fs::exists(work / "mix" / "out.txt"));
        CHECK_FALSE(fs::exists(work / "out.txt"));
        CHECK_FALSE(fs::exists(dir.path / "a" / "b" / "out.txt"));
        CHECK_FALSE(fs::exists(dir.path / "a" / "out.txt"));
        CHECK_FALSE(fs::exists(dir.path / "out.txt"));
        CHECK(
            browser.status_bar().message().contains("mix.tar: 1 entry with unsafe names left out"));

        browser.extract_here({series_work / "ok.tar", series_work / "mix.tar"});
        REQUIRE(idle());
        CHECK(read_file(series_work / "ok.txt") == "1");
        CHECK(read_file(series_work / "mix" / "dobry.txt") == "ok");
        CHECK(read_file(series_work / "mix" / "tmp" / "out.txt") == "abs");
        CHECK(browser.status_bar().message() == "mix.tar: 1 entry with unsafe names left out");

        browser.go_to(work / "mix.tar", "dobry.txt");
        REQUIRE(idle());
        press(XKB_KEY_c, {.ctrl = true});
        browser.go_to(copy_out, "");
        REQUIRE(idle());
        press(XKB_KEY_v, {.ctrl = true});
        REQUIRE(idle());
        CHECK(read_file(copy_out / "dobry.txt") == "ok");
        CHECK_FALSE(browser.status_bar().message().contains("unsafe names"));
    }
}

TEST_CASE("extract: an item is placed without replacing, with or without RENAME_NOREPLACE") {
    for (const bool noreplace : {true, false}) {
        CAPTURE(noreplace);
        TempDir dir;
        const auto place = [&](const char* from, const char* to) {
            return noreplace ? nordend::fs::place_new_at(AT_FDCWD, (dir.path / from).c_str(),
                                                         AT_FDCWD, (dir.path / to).c_str())
                             : nordend::fs::place_new_at_without_noreplace(
                                   AT_FDCWD, (dir.path / from).c_str(), AT_FDCWD,
                                   (dir.path / to).c_str());
        };
        const auto text = [&](const char* name) { return read_file(dir.path / name); };
        std::ofstream{dir.path / ".part"} << "new";
        std::ofstream{dir.path / "taken.zip"} << "old";
        CHECK(place(".part", "taken.zip") == std::errc::file_exists);
        CHECK(text("taken.zip") == "old");
        CHECK(fs::exists(dir.path / ".part"));
        CHECK_FALSE(place(".part", "free.zip"));
        CHECK(text("free.zip") == "new");
        CHECK_FALSE(fs::exists(dir.path / ".part"));

        fs::create_directories(dir.path / ".staging" / "photos");
        fs::create_directory(dir.path / "photos");
        CHECK(place(".staging/photos", "photos") == std::errc::file_exists);
        CHECK(fs::is_empty(dir.path / "photos"));
        CHECK_FALSE(place(".staging/photos", "photos 2"));
        CHECK(fs::is_directory(dir.path / "photos 2"));
        CHECK_FALSE(fs::exists(dir.path / ".staging" / "photos"));

        fs::create_symlink("free.zip", dir.path / ".link");
        CHECK(place(".link", "free.zip") == std::errc::file_exists);
        CHECK_FALSE(place(".link", "link"));
        CHECK(fs::is_symlink(dir.path / "link"));
        CHECK(place("missing", "elsewhere") == std::errc::no_such_file_or_directory);
    }
}

TEST_CASE("extract: onto FAT, exFAT and NTFS, names they refuse get underscores at any depth") {
    TempDir dir;
    // No entry for "02:11/sub.": a folder made up from the name under it.
    dir.write("names.tar", tar_member("02:11/", "", '5') + tar_member("02:11/sub./a?b.", "deep") +
                               tar_member("notes.txt", "plain") + tar_end());
    for (const std::string_view type : {"vfat", "msdos", "exfat", "ntfs", "ntfs3", "fuseblk"}) {
        CAPTURE(type);
        const fs::path out = dir.path / type;
        fs::create_directories(out);
        const TransferResult result =
            extract_onto(type, dir.path / "names.tar", {"02:11", "notes.txt"}, out);
        CHECK(result.errors.empty());
        CHECK(result.renamed == 3);
        CHECK(result.placed == std::vector<std::string>{"02_11", "notes.txt"});
        CHECK(
            result.items.front() ==
            nordend::fs::PlacedItem{.from = dir.path / "names.tar" / "02:11", .to = out / "02_11"});
        CHECK(read_file(out / "02_11" / "sub_" / "a_b_") == "deep");
        CHECK(no_staging(out));
    }

    const fs::path out = dir.path / "vfat";
    // Again: the changed name is taken, it gets "02_11 2".
    CHECK(extract_onto("vfat", dir.path / "names.tar", {"02:11"}, out).placed ==
          std::vector<std::string>{"02_11 2"});
    // From a folder inside.
    const TransferResult inside =
        extract_onto("vfat", dir.path / "names.tar" / "02:11" / "sub.", {"a?b."}, out);
    CHECK(inside.placed == std::vector<std::string>{"a_b_"});
    CHECK(inside.renamed == 1);
    CHECK(inside.items.front().from == dir.path / "names.tar" / "02:11" / "sub." / "a?b.");
    // Into a new folder, whose name changes too.
    const TransferResult into =
        extract_onto("vfat", dir.path / "names.tar", {"02:11", "notes.txt"}, out, "Trip: 1");
    CHECK(into.placed == std::vector<std::string>{"Trip_ 1"});
    CHECK(into.renamed == 4);
    CHECK(into.items.front() ==
          nordend::fs::PlacedItem{.from = dir.path / "names.tar", .to = out / "Trip_ 1"});
    CHECK(read_file(out / "Trip_ 1" / "02_11" / "sub_" / "a_b_") == "deep");

    // Any other disk takes them as they are.
    const fs::path other = dir.path / "other";
    fs::create_directories(other);
    const TransferResult same =
        extract_onto("ext4", dir.path / "names.tar", {"02:11", "notes.txt"}, other);
    CHECK(same.errors.empty());
    CHECK(same.renamed == 0);
    CHECK(read_file(other / "02:11" / "sub." / "a?b.") == "deep");
}

TEST_CASE("extract: onto FAT, a changed name never takes another entry's") {
    TempDir dir;
    std::string tar;
    for (const std::string folder : {"", "In/"}) {
        for (const std::string name :
             {"a?b.jpg", "a:b.jpg", "A_b.jpg", "a?b.jpg.xmp", "a?b_01.jpg.xmp", "d:"}) {
            tar += tar_member(folder + name, name);
        }
        tar += tar_member(folder + "d_/x", "x");
    }
    dir.write("names.tar", tar + tar_end());
    const fs::path out = dir.path / "out";
    fs::create_directories(out);
    const std::vector<std::string> all{"a:b.jpg",        "a?b.jpg", "A_b.jpg", "a?b.jpg.xmp",
                                       "a?b_01.jpg.xmp", "d:",      "d_",      "In"};
    const TransferResult result = extract_onto("vfat", dir.path / "names.tar", all, out);
    CHECK(result.errors.empty());
    CHECK(result.renamed == 10);
    for (const fs::path& folder : {out, out / "In"}) {
        CAPTURE(folder);
        CHECK(read_file(folder / "A_b.jpg") == "A_b.jpg");
        CHECK(read_file(folder / "a_b 2.jpg") == "a:b.jpg");
        CHECK(read_file(folder / "a_b 3.jpg") == "a?b.jpg");
        CHECK(read_file(folder / "a_b 3.jpg.xmp") == "a?b.jpg.xmp");
        CHECK(read_file(folder / "a_b 3_01.jpg.xmp") == "a?b_01.jpg.xmp");
        CHECK(read_file(folder / "d_ 2") == "d:");
        CHECK(read_file(folder / "d_" / "x") == "x");
    }

    // The same name when it is extracted alone.
    fs::create_directories(dir.path / "alone");
    CHECK(extract_onto("vfat", dir.path / "names.tar", {"a?b.jpg"}, dir.path / "alone").placed ==
          std::vector<std::string>{"a_b 3.jpg"});
}

TEST_CASE("extract: onto FAT, of names that differ only in case the others get a number") {
    TempDir dir;
    dir.write("names.tar", tar_member("A.txt", "A") + tar_member("a.txt", "a") +
                               tar_member("Day/x", "Day") + tar_member("day/x", "day") +
                               tar_member("link", "", '2', "day/x") + tar_end());
    const fs::path out = dir.path / "out";
    fs::create_directories(out);
    const TransferResult result =
        extract_onto("vfat", dir.path / "names.tar", {"A.txt", "a.txt", "Day", "day", "link"}, out);
    CHECK(result.errors.empty());
    CHECK(result.renamed == 2);
    CHECK(read_file(out / "A.txt") == "A");
    CHECK(read_file(out / "a 2.txt") == "a");
    CHECK(read_file(out / "Day" / "x") == "Day");
    CHECK(read_file(out / "day 2" / "x") == "day");
    CHECK(fs::read_symlink(out / "link") == "day 2/x");

    // One on its own keeps its name.
    const fs::path alone = dir.path / "alone";
    fs::create_directories(alone);
    CHECK(extract_onto("vfat", dir.path / "names.tar", {"a.txt"}, alone).placed ==
          std::vector<std::string>{"a.txt"});
}

TEST_CASE("extract: onto FAT, many entries wanting one name each get their own") {
    TempDir dir;
    std::string tar;
    std::vector<std::string> names;
    constexpr std::string_view refused = R"(:*?"<>|)";
    for (const char a : refused) {
        for (const char b : refused) {
            for (const char c : refused) {
                names.push_back({a, b, c});
                tar += tar_member(names.back(), names.back());
            }
        }
    }
    dir.write("names.tar", tar + tar_end());
    const fs::path out = dir.path / "out";
    fs::create_directories(out);
    const TransferResult result = extract_onto("vfat", dir.path / "names.tar", names, out);
    CHECK(result.errors.empty());
    CHECK(result.renamed == names.size());
    std::vector<std::string> contents;
    for (const std::string& name : names_in(out)) {
        contents.push_back(read_file(out / name));
    }
    std::ranges::sort(contents);
    std::ranges::sort(names);
    CHECK(contents == names);
}

TEST_CASE("extract: onto NTFS, links follow the entries whose names changed") {
    TempDir dir;
    fs::create_directories(dir.path / "outside");
    dir.write("outside/secret", "secret\n");
    dir.write(
        "links.tar",
        tar_member("t:p/", "", '5') + tar_member("t:p/s:b/f?", "inside\n") +
            tar_member("t:p/hard:", "", '1', "t:p/s:b/f?") +
            tar_member("t:p/file", "", '2', "s:b/f?") + tar_member("t:p/dir:", "", '2', ".//s:b/") +
            // Through a link, whose folder has names of its own.
            tar_member("t:p/through", "", '2', "dir:/f?") +
            tar_member("t:p/s:b/back", "", '2', "../hard:") +
            tar_member("t:p/linked/up", "", '2', "../dir:/../hard:") +
            tar_member("t:p/loop:", "", '2', "loop:/x") + tar_member("t:p/lost", "", '2', "gone:") +
            tar_member("t:p/absolute", "", '2', "/etc/passwd") +
            tar_member("t:p/above", "", '2', "../t:p/s:b/f?") + tar_member("t:p/s", "", '2', ".") +
            tar_member("t:p/out:", "", '2', "s/s/../../outside/secret") + tar_end());
    const fs::path out = dir.path / "out";
    fs::create_directories(out);
    const TransferResult result = extract_onto("ntfs3", dir.path / "links.tar", {"t:p"}, out);
    CHECK(result.placed == std::vector<std::string>{"t_p"});
    const fs::path top = out / "t_p";
    CHECK(fs::hard_link_count(top / "s_b" / "f_") == 2);
    CHECK(read_file(top / "hard_") == "inside\n");
    CHECK(fs::read_symlink(top / "file") == "s_b/f_");
    CHECK(fs::read_symlink(top / "dir_") == ".//s_b/");
    CHECK(fs::read_symlink(top / "through") == "dir_/f_");
    CHECK(fs::read_symlink(top / "s_b" / "back") == "../hard_");
    CHECK(fs::read_symlink(top / "linked" / "up") == "../dir_/../hard_");
    for (const fs::path& link :
         {top / "file", top / "through", top / "s_b" / "back", top / "linked" / "up"}) {
        CAPTURE(link);
        CHECK(read_file(link) == "inside\n");
    }
    // Errors name the entries as the archive does.
    std::vector<std::string> errors = result.errors;
    std::ranges::sort(errors);
    REQUIRE(errors.size() == 5);
    CHECK(errors[0] == "t:p/above: a link leading outside, left out");
    CHECK(errors[1] == "t:p/absolute: a link leading outside, left out");
    CHECK(errors[2] == "t:p/loop:: a link to nothing extracted, left out");
    CHECK(errors[3] == "t:p/lost: a link to nothing extracted, left out");
    CHECK(errors[4] == "t:p/out:: a link leading outside, left out");
    CHECK(names_in(top) ==
          std::vector<std::string>{"dir_", "file", "hard_", "linked", "s", "s_b", "through"});
    CHECK(result.renamed == 5);  // t:p, s:b, f?, hard:, dir:
    CHECK(no_staging(out));
}

TEST_CASE("extract: overflowing ZIP64 entry sizes saturate and are refused") {
    const auto put16 = [](std::string& out, std::uint32_t value) {
        out.push_back(static_cast<char>(value & 0xFFU));
        out.push_back(static_cast<char>((value >> 8U) & 0xFFU));
    };
    const auto put32 = [&put16](std::string& out, std::uint32_t value) {
        put16(out, value & 0xFFFFU);
        put16(out, value >> 16U);
    };
    const auto put64 = [&put32](std::string& out, std::uint64_t value) {
        put32(out, static_cast<std::uint32_t>(value & 0xFFFFFFFFU));
        put32(out, static_cast<std::uint32_t>(value >> 32U));
    };

    // Two ZIP64 entries each claiming 2^63 bytes: wrapping uint64_t would sum to 0.
    constexpr std::uint64_t kHalf = std::uint64_t{1} << 63U;
    std::string zip;
    std::vector<std::uint32_t> locals;
    const std::vector<std::string> names{"pad1.bin", "pad2.bin"};
    std::string extra;
    put16(extra, 0x0001);
    put16(extra, 8);
    put64(extra, kHalf);

    for (const std::string& name : names) {
        locals.push_back(static_cast<std::uint32_t>(zip.size()));
        put32(zip, 0x04034B50);
        put16(zip, 45);
        put16(zip, 0);
        put16(zip, 0);  // stored
        put16(zip, 0);
        put16(zip, 0x5B6F);
        put32(zip, 0);
        put32(zip, 0);
        put32(zip, 0xFFFFFFFFU);
        put16(zip, static_cast<std::uint32_t>(name.size()));
        put16(zip, static_cast<std::uint32_t>(extra.size()));
        zip += name;
        zip += extra;
    }
    const auto directory = static_cast<std::uint32_t>(zip.size());
    for (std::size_t i = 0; i < names.size(); ++i) {
        put32(zip, 0x02014B50);
        put16(zip, (3U << 8U) | 45U);
        put16(zip, 45);
        put16(zip, 0);
        put16(zip, 0);
        put16(zip, 0);
        put16(zip, 0x5B6F);
        put32(zip, 0);
        put32(zip, 0);
        put32(zip, 0xFFFFFFFFU);
        put16(zip, static_cast<std::uint32_t>(names[i].size()));
        put16(zip, static_cast<std::uint32_t>(extra.size()));
        put16(zip, 0);
        put16(zip, 0);
        put16(zip, 0);
        put32(zip, 0100644U << 16U);
        put32(zip, locals[i]);
        zip += names[i];
        zip += extra;
    }
    const auto directory_size = static_cast<std::uint32_t>(zip.size()) - directory;
    put32(zip, 0x06054B50);
    put16(zip, 0);
    put16(zip, 0);
    put16(zip, static_cast<std::uint32_t>(names.size()));
    put16(zip, static_cast<std::uint32_t>(names.size()));
    put32(zip, directory_size);
    put32(zip, directory);
    put16(zip, 0);

    TempDir dir;
    dir.write("overflow.zip", zip);
    const fs::path out = dir.path / "out";
    fs::create_directories(out);
    const TransferResult result = extract(dir.path / "overflow.zip", names, out);
    CHECK_FALSE(result.refused.empty());
    CHECK(names_in(out).empty());
}

TEST_CASE("extract: onto a gvfs mount writes files through a temporary name and checks size") {
    TempDir dir;
    const std::string big(5000, 'x');
    dir.write("trip.tar",
              tar_member("Trip/small.txt", "small") + tar_member("Trip/big.jpg", big) + tar_end());

    const auto restore_reader = [] {
        nordend::archive::set_entry_reader([](const fs::path& path, nordend::archive::Format format,
                                              const nordend::archive::Entry& entry, int out_fd,
                                              std::uint64_t max_bytes) {
            const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
            if (fd < 0) {
                return nordend::archive::Read{.failure = nordend::archive::Failure::unreadable,
                                              .detail = "it could not be opened",
                                              .bytes = 0};
            }
            nordend::archive::Read read =
                nordend::formats::archive::read_entry(fd, format, entry, out_fd, max_bytes);
            ::close(fd);
            return read;
        });
    };

    struct RestoreGuard {
        std::function<void()> restore;

        explicit RestoreGuard(std::function<void()> fn) : restore{std::move(fn)} {}

        ~RestoreGuard() { restore(); }

        RestoreGuard(const RestoreGuard&) = delete;
        RestoreGuard& operator=(const RestoreGuard&) = delete;
        RestoreGuard(RestoreGuard&&) = delete;
        RestoreGuard& operator=(RestoreGuard&&) = delete;
    } const guard{restore_reader};

    // On gvfs, files go through a temporary name and vanish on server refusal before rename.
    {
        const fs::path out = dir.path / "gvfs";
        fs::create_directories(out);
        bool saw_temp = false;
        bool saw_direct = false;
        nordend::archive::set_entry_reader(
            [&](const fs::path& path, nordend::archive::Format format,
                const nordend::archive::Entry& entry, int out_fd, std::uint64_t max_bytes) {
                const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
                REQUIRE(fd >= 0);
                nordend::archive::Read read =
                    nordend::formats::archive::read_entry(fd, format, entry, out_fd, max_bytes);
                ::close(fd);
                std::error_code ignored;
                const fs::path target =
                    fs::read_symlink(std::format("/proc/self/fd/{}", out_fd), ignored);
                const std::string name = target.filename().string();
                if (name.starts_with(".nordend-part-")) {
                    saw_temp = true;
                } else {
                    saw_direct = true;
                }
                if (entry.path == "Trip/big.jpg" && !target.empty()) {
                    ::unlink(target.c_str());
                }
                return read;
            });

        const TransferResult result =
            extract_onto("fuse.gvfsd-fuse", dir.path / "trip.tar", {"Trip"}, out);
        CHECK(saw_temp);
        CHECK_FALSE(saw_direct);
        CHECK(result.files_done == 1);
        REQUIRE(result.errors.size() == 1);
        CHECK(result.errors[0].starts_with("Trip/big.jpg:"));
        CHECK(read_file(out / "Trip" / "small.txt") == "small");
        CHECK_FALSE(fs::exists(out / "Trip" / "big.jpg"));
        CHECK(no_staging(out));
    }

    // Plain disk: files still write directly under their own names inside staging.
    {
        const fs::path out = dir.path / "plain";
        fs::create_directories(out);
        bool saw_temp = false;
        nordend::archive::set_entry_reader(
            [&](const fs::path& path, nordend::archive::Format format,
                const nordend::archive::Entry& entry, int out_fd, std::uint64_t max_bytes) {
                const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
                REQUIRE(fd >= 0);
                nordend::archive::Read read =
                    nordend::formats::archive::read_entry(fd, format, entry, out_fd, max_bytes);
                ::close(fd);
                std::error_code ignored;
                const fs::path target =
                    fs::read_symlink(std::format("/proc/self/fd/{}", out_fd), ignored);
                if (target.filename().string().starts_with(".nordend-part-")) {
                    saw_temp = true;
                }
                return read;
            });

        const TransferResult result = extract(dir.path / "trip.tar", {"Trip"}, out);
        CHECK_FALSE(saw_temp);
        CHECK(result.errors.empty());
        CHECK(result.files_done == 2);
        CHECK(read_file(out / "Trip" / "big.jpg") == big);
    }
}

TEST_CASE("extract: folders without archive entries use umask while staging stays 0700") {
    struct UmaskGuard {
        mode_t previous;

        explicit UmaskGuard(mode_t mask) : previous{::umask(mask)} {}

        ~UmaskGuard() { ::umask(previous); }

        UmaskGuard(const UmaskGuard&) = delete;
        UmaskGuard& operator=(const UmaskGuard&) = delete;
    };

    const auto mode_of = [](const fs::path& path) -> mode_t {
        struct stat info{};
        REQUIRE(::stat(path.c_str(), &info) == 0);
        return info.st_mode & 07777U;
    };

    TempDir dir;
    // Implicit parents top/ and top/sub/ have no directory entries; explicit/ has its own 0700
    // entry.
    dir.write("dirs.tar", tar_member("top/sub/f.txt", "hello") +
                              tar_member("explicit/", "", '5', {}, 0700) +
                              tar_member("explicit/g.txt", "kept") + tar_end());

    {
        const UmaskGuard mask{022};
        const fs::path out = dir.path / "out_022";
        fs::create_directories(out);

        bool checked_staging = false;
        TransferCallbacks callbacks;
        callbacks.progress = [&](const nordend::fs::TransferProgress&) {
            if (checked_staging) {
                return;
            }
            for (const fs::directory_entry& entry : fs::directory_iterator{out}) {
                if (entry.path().filename().string().starts_with(".nordend-extract-")) {
                    CHECK(mode_of(entry.path()) == 0700U);
                    checked_staging = true;
                }
            }
        };

        const TransferResult result =
            extract(dir.path / "dirs.tar", {"top", "explicit"}, out, {}, callbacks);
        CHECK(result.errors.empty());
        CHECK(checked_staging);
        CHECK(mode_of(out / "top") == 0755U);
        CHECK(mode_of(out / "top" / "sub") == 0755U);
        CHECK(mode_of(out / "explicit") == 0700U);

        // extract_into folder also has no archive entry and takes permissions from umask.
        const TransferResult into = extract(dir.path / "dirs.tar", {"top"}, out, "wrapped");
        CHECK(into.errors.empty());
        CHECK(mode_of(out / "wrapped") == 0755U);
        CHECK(mode_of(out / "wrapped" / "top") == 0755U);
        CHECK(mode_of(out / "wrapped" / "top" / "sub") == 0755U);
    }

    {
        const UmaskGuard mask{077};
        const fs::path out = dir.path / "out_077";
        fs::create_directories(out);
        const TransferResult result = extract(dir.path / "dirs.tar", {"top"}, out);
        CHECK(result.errors.empty());
        CHECK(mode_of(out / "top") == 0700U);
        CHECK(mode_of(out / "top" / "sub") == 0700U);
    }
}

TEST_CASE("extract: overlapping zip entries are refused and create nothing") {
    const auto put16 = [](std::string& out, std::uint32_t v) {
        out.push_back(static_cast<char>(v & 0xFFU));
        out.push_back(static_cast<char>((v >> 8U) & 0xFFU));
    };
    const auto put32 = [&put16](std::string& out, std::uint32_t v) {
        put16(out, v & 0xFFFFU);
        put16(out, v >> 16U);
    };

    std::string zip;
    // "one" spans [0, 73), overlapping "two" at [40, 83); both local headers carry matching names.
    put32(zip, 0x04034B50);
    put16(zip, 20);
    put16(zip, 0);
    put16(zip, 0);
    put16(zip, 0);
    put16(zip, 0x5B6F);
    put32(zip, 0);
    put32(zip, 40);
    put32(zip, 40);
    put16(zip, 3);
    put16(zip, 0);
    zip += "one";
    zip += "1234567";
    REQUIRE(zip.size() == 40);

    put32(zip, 0x04034B50);
    put16(zip, 20);
    put16(zip, 0);
    put16(zip, 0);
    put16(zip, 0);
    put16(zip, 0x5B6F);
    put32(zip, 0);
    put32(zip, 10);
    put32(zip, 10);
    put16(zip, 3);
    put16(zip, 0);
    zip += "two";
    zip += "0123456789";

    const auto directory = static_cast<std::uint32_t>(zip.size());
    const auto central = [&](std::string_view name, std::uint32_t size, std::uint32_t local) {
        put32(zip, 0x02014B50);
        put16(zip, (3U << 8U) | 20U);
        put16(zip, 20);
        put16(zip, 0);
        put16(zip, 0);
        put16(zip, 0);
        put16(zip, 0x5B6F);
        put32(zip, 0);
        put32(zip, size);
        put32(zip, size);
        put16(zip, static_cast<std::uint32_t>(name.size()));
        put16(zip, 0);
        put16(zip, 0);
        put16(zip, 0);
        put16(zip, 0);
        put32(zip, 0100644U << 16U);
        put32(zip, local);
        zip += name;
    };
    central("one", 40, 0);
    central("two", 10, 40);
    const auto directory_size = static_cast<std::uint32_t>(zip.size()) - directory;
    put32(zip, 0x06054B50);
    put16(zip, 0);
    put16(zip, 0);
    put16(zip, 2);
    put16(zip, 2);
    put32(zip, directory_size);
    put32(zip, directory);
    put16(zip, 0);

    TempDir dir;
    dir.write("overlap.zip", zip);
    const fs::path out = dir.path / "out";
    fs::create_directories(out);

    const TransferResult result = extract(dir.path / "overlap.zip", {"one", "two"}, out);
    CHECK(result.refused.contains("two entries share their bytes"));
    CHECK(result.files_done == 0);
    CHECK(result.placed.empty());
    CHECK(names_in(out).empty());
    CHECK(no_staging(out));
}

TEST_CASE("extract: undo leaves a pre-existing sidecar and removes one from the archive") {
    TempDir dir;
    nordend::fs::forget_archive_trees();
    const nordend::fs::TrashSources before_trash = nordend::fs::trash_sources();

    struct TrashSourcesGuard {
        nordend::fs::TrashSources previous;

        ~TrashSourcesGuard() { nordend::fs::set_trash_sources(previous); }
    } const trash_guard{before_trash};

    nordend::fs::set_trash_sources(
        {.home = dir.path / "Trash", .tops = std::vector<fs::path>{}, .uid = ::geteuid()});

    nordend::core::EventLoop loop;
    nordend::core::WorkerPool pool{loop, 2};
    nordend::fs::DirectoryWatcher watcher{loop};
    nordend::views::Browser browser{loop,    pool,
                                    watcher, nordend::fs::MimeDatabase::load(),
                                    [] {},   [](nordend::ui::CursorShape /*shape*/) {}};
    browser.set_home_trash(dir.path / "Trash");
    const auto idle = [&] {
        return run_until(loop,
                         [&] { return !browser.loading() && browser.transfers_pending() == 0; });
    };
    const auto press = [&](xkb_keysym_t keysym, nordend::ui::Modifiers modifiers = {}) {
        nordend::ui::KeyEvent event;
        event.keysym = keysym;
        event.modifiers = modifiers;
        browser.key(event, nordend::views::Browser::Clock::now());
    };

    SUBCASE("Extract Here leaves pre-existing .xmp byte-for-byte on undo") {
        const fs::path work = dir.path / "single";
        fs::create_directories(work);
        dir.write("single/IMG.jpg.xmp", "MY EDITS\n");
        dir.write("single/one.tar", tar_member("IMG.jpg", "photo") + tar_end());

        browser.extract_here(work / "one.tar");
        REQUIRE(idle());
        REQUIRE(fs::exists(work / "IMG.jpg"));

        press(XKB_KEY_z, {.ctrl = true});
        REQUIRE(idle());
        CHECK_FALSE(fs::exists(work / "IMG.jpg"));
        CHECK(fs::exists(work / "IMG.jpg.xmp"));
        CHECK(read_file(work / "IMG.jpg.xmp") == "MY EDITS\n");
    }

    SUBCASE("Ctrl+C and Ctrl+V: archive .xmp is undone, pre-existing .xmp stays") {
        const fs::path out_pair = dir.path / "pair_out";
        const fs::path out_stranger = dir.path / "stranger_out";
        fs::create_directories(out_pair);
        fs::create_directories(out_stranger);
        dir.write("pair.tar", tar_member("IMG.jpg", "photo") +
                                  tar_member("IMG.jpg.xmp", "from archive") + tar_end());
        dir.write("stranger_out/IMG.jpg.xmp", "USER XMP\n");

        browser.go_to(dir.path / "pair.tar", "");
        REQUIRE(idle());
        press(XKB_KEY_a, {.ctrl = true});
        press(XKB_KEY_c, {.ctrl = true});
        browser.go_to(out_pair, "");
        REQUIRE(idle());
        press(XKB_KEY_v, {.ctrl = true});
        REQUIRE(idle());
        REQUIRE(fs::exists(out_pair / "IMG.jpg"));
        REQUIRE(fs::exists(out_pair / "IMG.jpg.xmp"));

        press(XKB_KEY_z, {.ctrl = true});
        REQUIRE(idle());
        CHECK_FALSE(fs::exists(out_pair / "IMG.jpg"));
        CHECK_FALSE(fs::exists(out_pair / "IMG.jpg.xmp"));

        browser.go_to(dir.path / "pair.tar", "IMG.jpg");
        REQUIRE(idle());
        press(XKB_KEY_c, {.ctrl = true});
        browser.go_to(out_stranger, "");
        REQUIRE(idle());
        press(XKB_KEY_v, {.ctrl = true});
        REQUIRE(idle());
        REQUIRE(fs::exists(out_stranger / "IMG.jpg"));

        press(XKB_KEY_z, {.ctrl = true});
        REQUIRE(idle());
        CHECK_FALSE(fs::exists(out_stranger / "IMG.jpg"));
        CHECK(fs::exists(out_stranger / "IMG.jpg.xmp"));
        CHECK(read_file(out_stranger / "IMG.jpg.xmp") == "USER XMP\n");
    }

    SUBCASE("colliding name checks sidecars under the final numbered name") {
        const fs::path work = dir.path / "numbered";
        fs::create_directories(work);
        dir.write("numbered/IMG.jpg", "existing photo");
        dir.write("numbered/IMG 2.jpg.xmp", "SECOND EDITS\n");
        dir.write("numbered/one.tar", tar_member("IMG.jpg", "from archive") + tar_end());

        browser.extract_here(work / "one.tar");
        REQUIRE(idle());
        REQUIRE(fs::exists(work / "IMG 2.jpg"));

        press(XKB_KEY_z, {.ctrl = true});
        REQUIRE(idle());
        CHECK_FALSE(fs::exists(work / "IMG 2.jpg"));
        CHECK(read_file(work / "IMG.jpg") == "existing photo");
        CHECK(read_file(work / "IMG 2.jpg.xmp") == "SECOND EDITS\n");
    }

    SUBCASE("series: undo, redo, undo keeps pre-existing .xmp and cycles extracted ones") {
        const fs::path work = dir.path / "series";
        fs::create_directories(work);
        dir.write("series/A.jpg.xmp", "MY EDITS\n");
        dir.write("series/a.tar", tar_member("A.jpg", "photo a") + tar_end());
        dir.write("series/b.tar", tar_member("B.jpg", "photo b") + tar_end());
        dir.write("series/c.tar", tar_member("B.jpg.xmp", "archive b") + tar_end());

        browser.extract_here({work / "a.tar", work / "b.tar", work / "c.tar"});
        REQUIRE(idle());
        REQUIRE(fs::exists(work / "A.jpg"));
        REQUIRE(fs::exists(work / "B.jpg"));
        REQUIRE(fs::exists(work / "B.jpg.xmp"));

        press(XKB_KEY_z, {.ctrl = true});
        REQUIRE(idle());
        CHECK_FALSE(fs::exists(work / "A.jpg"));
        CHECK_FALSE(fs::exists(work / "B.jpg"));
        CHECK_FALSE(fs::exists(work / "B.jpg.xmp"));
        CHECK(read_file(work / "A.jpg.xmp") == "MY EDITS\n");

        press(XKB_KEY_z, {.ctrl = true, .shift = true});
        REQUIRE(idle());
        CHECK(read_file(work / "A.jpg") == "photo a");
        CHECK(read_file(work / "B.jpg") == "photo b");
        CHECK(read_file(work / "B.jpg.xmp") == "archive b");
        CHECK(read_file(work / "A.jpg.xmp") == "MY EDITS\n");

        press(XKB_KEY_z, {.ctrl = true});
        REQUIRE(idle());
        CHECK_FALSE(fs::exists(work / "A.jpg"));
        CHECK_FALSE(fs::exists(work / "B.jpg"));
        CHECK_FALSE(fs::exists(work / "B.jpg.xmp"));
        CHECK(read_file(work / "A.jpg.xmp") == "MY EDITS\n");

        const fs::path reverse = dir.path / "series_reverse";
        fs::create_directories(reverse);
        dir.write("series_reverse/xmp.tar", tar_member("C.jpg.xmp", "archive c") + tar_end());
        dir.write("series_reverse/photo.tar", tar_member("C.jpg", "photo c") + tar_end());

        browser.extract_here({reverse / "xmp.tar", reverse / "photo.tar"});
        REQUIRE(idle());
        REQUIRE(fs::exists(reverse / "C.jpg"));
        REQUIRE(fs::exists(reverse / "C.jpg.xmp"));

        press(XKB_KEY_z, {.ctrl = true});
        REQUIRE(idle());
        CHECK_FALSE(fs::exists(reverse / "C.jpg"));
        CHECK_FALSE(fs::exists(reverse / "C.jpg.xmp"));

        press(XKB_KEY_z, {.ctrl = true, .shift = true});
        REQUIRE(idle());
        CHECK(read_file(reverse / "C.jpg") == "photo c");
        CHECK(read_file(reverse / "C.jpg.xmp") == "archive c");

        press(XKB_KEY_z, {.ctrl = true});
        REQUIRE(idle());
        CHECK_FALSE(fs::exists(reverse / "C.jpg"));
        CHECK_FALSE(fs::exists(reverse / "C.jpg.xmp"));
    }

    SUBCASE("unreadable destination disables undo for files, not for folder extraction") {
        if (::geteuid() == 0) {
            return;
        }
        const fs::path file_out = dir.path / "locked_file";
        const fs::path folder_out = dir.path / "locked_folder";
        fs::create_directories(file_out);
        fs::create_directories(folder_out);
        dir.write("one.tar", tar_member("IMG.jpg", "photo") + tar_end());
        dir.write("two.tar", tar_member("a.txt", "1") + tar_member("b.txt", "2") + tar_end());

        struct RestoreMode {
            fs::path path;

            ~RestoreMode() { static_cast<void>(::chmod(path.c_str(), 0755)); }
        };

        const auto run_locking = [&](const fs::path& archive, std::vector<std::string> names,
                                     const fs::path& out, std::string into) {
            const RestoreMode restore{out};
            bool locked = false;
            nordend::core::CancelToken token;
            TransferCallbacks callbacks;
            callbacks.progress = [&](const nordend::fs::TransferProgress& progress) {
                if (!locked && progress.files_done > 0) {
                    locked = ::chmod(out.c_str(), 0300) == 0;
                }
            };
            const TransferResult result = run_extract({.kind = TransferKind::copy,
                                                       .source = archive,
                                                       .names = std::move(names),
                                                       .destination = out,
                                                       .force_copy = false,
                                                       .extract_into = std::move(into),
                                                       .from_archive = true},
                                                      token, callbacks);
            CHECK(locked);
            return result;
        };

        const TransferResult file_result =
            run_locking(dir.path / "one.tar", {"IMG.jpg"}, file_out, {});
        CHECK(file_result.placed == std::vector<std::string>{"IMG.jpg"});
        CHECK(file_result.no_undo);

        const TransferResult folder_result =
            run_locking(dir.path / "two.tar", {"a.txt", "b.txt"}, folder_out, "two");
        CHECK(folder_result.placed == std::vector<std::string>{"two"});
        CHECK_FALSE(folder_result.no_undo);
    }
}
