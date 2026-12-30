// Extracting from an archive (ROADMAP 0.9.0, step 4): run_extract with the engine in this process
// (tests/main.cpp), and Ctrl+C, Ctrl+V and "Extract Here" in the Browser.
#include "nordend/fs/extract.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <fcntl.h>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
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
