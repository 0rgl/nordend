// Archives seen as folders (ROADMAP 0.9.0): the tree made from an engine's listing, where a path
// goes into an archive, and DirectoryModel showing a folder inside one (the engine in this
// process, as tests/main.cpp sets it).
#include "nordend/fs/archive_folder.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>
#include <xkbcommon/xkbcommon-keysyms.h>

#include <doctest/doctest.h>

#include "in_process_lister.hpp"
#include "nordend/archive/archive.hpp"
#include "nordend/core/event_loop.hpp"
#include "nordend/core/worker_pool.hpp"
#include "nordend/fs/directory_model.hpp"
#include "nordend/fs/directory_watcher.hpp"
#include "nordend/fs/extract.hpp"
#include "nordend/fs/mime.hpp"
#include "nordend/preview/preview.hpp"
#include "nordend/views/browser.hpp"
#include "nordend/views/status_bar.hpp"
#include "temp_dir.hpp"

using nordend::archive::Entry;
using nordend::archive::Format;
using nordend::archive::Listing;
using nordend::archive::Type;
using nordend::core::EventLoop;
using nordend::core::WorkerPool;
using nordend::fs::ArchiveTree;
using nordend::fs::DirectoryModel;
using nordend::test::TempDir;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

namespace {

const fs::path kArchives = fs::path{NORDEND_TEST_DATA} / "archive";

Entry item(std::string path, Type type = Type::file, std::uint64_t size = 1) {
    Entry entry;
    entry.path = std::move(path);
    entry.type = type;
    entry.size = size;
    return entry;
}

std::vector<std::string> names_of(const std::vector<nordend::fs::Entry>* entries) {
    std::vector<std::string> names;
    if (entries != nullptr) {
        for (const nordend::fs::Entry& entry : *entries) {
            names.push_back(entry.name + (entry.is_directory() ? "/" : ""));
        }
    }
    std::ranges::sort(names);
    return names;
}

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

struct Fixture {
    TempDir dir;
    EventLoop loop;
    WorkerPool pool{loop, 2};
    nordend::fs::DirectoryWatcher watcher{loop};
    DirectoryModel model{loop, pool, watcher, nordend::fs::MimeDatabase::load(), 10ms};
    bool loaded = false;

    Fixture() {
        nordend::fs::forget_archive_trees();
        model.set_change_handler([this](const nordend::fs::ModelChange& change) {
            loaded = loaded || change.loaded || (change.reset && model.error());
        });
        fs::copy_file(kArchives / "basic.zip", dir.path / "basic.zip");
        dir.write("notes.txt", "not an archive\n");
    }

    void open(const fs::path& path) {
        loaded = false;
        model.open(path);
        REQUIRE(run_until(loop, [this] { return loaded && !model.loading(); }));
    }

    [[nodiscard]] std::vector<std::string> names() const {
        std::vector<std::string> out;
        for (const nordend::fs::Entry& entry : model.listing().entries()) {
            out.push_back(entry.name + (entry.is_directory() ? "/" : ""));
        }
        std::ranges::sort(out);
        return out;
    }
};

}  // namespace

TEST_CASE("archive folders: inner paths are made safe, or refused") {
    using nordend::fs::clean_inner_path;
    CHECK(clean_inner_path("") == std::string{});
    CHECK(clean_inner_path("./a//b/") == std::string{"a/b"});
    CHECK(clean_inner_path("/etc/passwd") == std::string{"etc/passwd"});  // as tar does
    CHECK(clean_inner_path("a/./b") == std::string{"a/b"});
    CHECK_FALSE(clean_inner_path("../evil").has_value());
    CHECK_FALSE(clean_inner_path("a/../../evil").has_value());
    CHECK_FALSE(clean_inner_path("a/..").has_value());
    CHECK_FALSE(clean_inner_path(std::string_view{"a\0b", 3}).has_value());
    CHECK_FALSE(clean_inner_path(std::string(256, 'n')).has_value());
    CHECK(clean_inner_path(std::string(255, 'n')).has_value());
}

TEST_CASE("archive folders: the tree makes up folders, leaves out what leads outside") {
    Listing listing;
    listing.format = Format::tar;
    listing.entries = {item("./top.txt"),
                       item("docs/a.txt"),
                       item("docs/deep/b.txt"),
                       item("../evil.txt"),
                       item("/abs/c.txt"),
                       item("docs/a.txt", Type::file, 99),  // a later one wins, as in tar
                       item("clash"),
                       item("clash/inside.txt"),  // a folder where a file is: the folder wins
                       item("empty/", Type::directory)};
    const ArchiveTree tree{listing, "", nullptr};
    CHECK(names_of(tree.folder("")) ==
          std::vector<std::string>{"abs/", "clash/", "docs/", "empty/", "top.txt"});
    CHECK(names_of(tree.folder("docs")) == std::vector<std::string>{"a.txt", "deep/"});
    CHECK(names_of(tree.folder("docs/deep")) == std::vector<std::string>{"b.txt"});
    CHECK(names_of(tree.folder("abs")) == std::vector<std::string>{"c.txt"});
    CHECK(names_of(tree.folder("clash")) == std::vector<std::string>{"inside.txt"});
    REQUIRE(tree.folder("empty") != nullptr);
    CHECK(tree.folder("empty")->empty());
    CHECK(tree.folder("nowhere") == nullptr);
    CHECK(tree.left_out() == 2);  // ../evil.txt, and the file "clash"
    REQUIRE(tree.entry("docs/a.txt") != nullptr);
    CHECK(tree.entry("docs/a.txt")->size == 99);
    CHECK(tree.entry("docs") == nullptr);  // only named by what is in it
    CHECK(tree.entry("clash") == nullptr);

    Listing gzip;
    gzip.format = Format::gzip;
    gzip.entries = {item("")};
    const ArchiveTree single{gzip, "notes.txt", nullptr};
    CHECK(names_of(single.folder("")) == std::vector<std::string>{"notes.txt"});
}

TEST_CASE("archive folders: the tree counts what it shows") {
    Listing listing;
    listing.format = Format::zip;
    Entry locked = item("docs/secret.txt", Type::file, 10);
    locked.unreadable = nordend::archive::Unreadable::encrypted;
    Entry squeezed = item("docs/deep/x.bin", Type::file, 100);
    squeezed.unreadable = nordend::archive::Unreadable::method;
    Entry link = item("to-top", Type::symlink, 0);
    link.link = "top.txt";
    listing.entries = {item("top.txt", Type::file, 5),
                       item("same.txt", Type::hardlink, 0),
                       locked,
                       squeezed,
                       link,
                       item("fifo", Type::other, 0),
                       item("../evil.txt", Type::file, 1000),  // left out: not counted
                       item("empty/", Type::directory, 0)};
    const ArchiveTree tree{listing, "", nullptr};
    CHECK(tree.totals() == nordend::fs::ArchiveTotals{.files = 4,
                                                      .folders = 3,  // docs, docs/deep, empty
                                                      .links = 1,
                                                      .others = 1,
                                                      .bytes = 115,
                                                      .encrypted = 1,
                                                      .unsupported = 1});
}

TEST_CASE(
    "archive folders: a tree kept untyped is not given where types are asked; a typed one does "
    "untyped") {
    TempDir dir;
    fs::copy_file(kArchives / "basic.zip", dir.path / "basic.zip");
    nordend::fs::forget_archive_trees();
    const std::shared_ptr<const nordend::fs::MimeDatabase> mime = nordend::fs::MimeDatabase::load();
    const auto untyped = nordend::fs::archive_tree(dir.path / "basic.zip", nullptr);
    const auto typed = nordend::fs::archive_tree(dir.path / "basic.zip", mime.get());
    CHECK(untyped != typed);
    CHECK(nordend::fs::archive_tree(dir.path / "basic.zip", mime.get()) == typed);
    CHECK(nordend::fs::archive_tree(dir.path / "basic.zip", nullptr) == untyped);
    // Typed first: asked without types, that one does (not listed again).
    nordend::fs::forget_archive_trees();
    const auto first = nordend::fs::archive_tree(dir.path / "basic.zip", mime.get());
    CHECK(nordend::fs::archive_tree(dir.path / "basic.zip", nullptr) == first);
    const std::vector<nordend::fs::Entry>* top = typed->folder("");
    REQUIRE(top != nullptr);
    const auto text = std::ranges::find(*top, "a.txt", &nordend::fs::Entry::name);
    REQUIRE(text != top->end());
    CHECK(mime->name(text->mime) == "text/plain");
}

TEST_CASE("archive folders: a listing no longer wanted ends, and its tree is not kept") {
    const TempDir dir;
    fs::copy_file(kArchives / "basic.zip", dir.path / "basic.zip");
    nordend::fs::forget_archive_trees();

    struct RestoreLister {
        ~RestoreLister() { nordend::archive::set_lister(list_in_process); }
    };

    const RestoreLister restore;
    std::atomic<int> started{0};
    std::atomic<int> ended{0};
    // As a slow share: it goes on until it is stopped, 20 s at most.
    nordend::archive::set_lister([&](const fs::path& /*path*/, const nordend::archive::Limits&,
                                     const nordend::archive::Stopped& stopped) {
        ++started;
        for (int i = 0; i < 2000 && !(stopped && stopped()); ++i) {
            std::this_thread::sleep_for(10ms);
        }
        ++ended;
        return Listing{.format = Format::unknown,
                       .failure = nordend::archive::Failure::unreadable,
                       .detail = "stopped",
                       .entries = {}};
    });
    const auto begun = std::chrono::steady_clock::now();
    const auto wait_for_start = [&](int count) {
        while (started < count && std::chrono::steady_clock::now() - begun < 10s) {
            std::this_thread::sleep_for(1ms);
        }
        REQUIRE(started == count);
    };

    SUBCASE("a preview") {
        const nordend::core::CancelToken token;
        auto summary = std::async(std::launch::async, [&] {
            return nordend::preview::summarize(dir.path / "basic.zip", "application/zip",
                                               nordend::preview::Kind::archive, nullptr, token);
        });
        wait_for_start(1);
        token.cancel();
        CHECK(summary.get().archive.has_value());
    }
    SUBCASE("a tar.gz over 3 GiB is not listed for the info pane") {
        const nordend::core::CancelToken token;
        token.cancel();  // a listing would end at once
        const auto listed = [&](const char* name, std::string_view type, std::uintmax_t size) {
            const fs::path archive = dir.path / name;
            std::ofstream{archive}.flush();
            fs::resize_file(archive, size);  // sparse
            return nordend::preview::summarize(archive, type, nordend::preview::Kind::archive,
                                               nullptr, token)
                .archive.has_value();
        };
        constexpr std::uintmax_t kMost = std::uintmax_t{3} << 30;
        CHECK_FALSE(listed("big.tar.gz", "application/x-compressed-tar", kMost + 1));
        CHECK(started == 0);
        CHECK(listed("big.zip", "application/zip", kMost + 1));
        --started;
        --ended;
        CHECK(listed("most.tar.gz", "application/x-compressed-tar", kMost));
    }
    SUBCASE("a folder in it, with the window closed") {
        EventLoop loop;
        WorkerPool pool{loop, 1};
        nordend::fs::DirectoryWatcher watcher{loop};
        DirectoryModel model{loop, pool, watcher, nordend::fs::MimeDatabase::load(), 10ms};
        model.open(dir.path / "basic.zip");
        REQUIRE(run_until(loop, [&] { return started == 1; }));
    }
    SUBCASE("extracting here, with the window closed") {
        EventLoop loop;
        WorkerPool pool{loop, 1};
        nordend::fs::DirectoryWatcher watcher{loop};
        nordend::views::Browser browser{loop,    pool,
                                        watcher, nordend::fs::MimeDatabase::load(),
                                        [] {},   [](nordend::ui::CursorShape) {}};
        browser.extract_here(dir.path / "basic.zip");
        wait_for_start(1);
    }
    SUBCASE("extracting, then Stop") {
        fs::create_directory(dir.path / "out");
        const nordend::core::CancelToken token;
        auto extracted = std::async(std::launch::async, [&] {
            return nordend::fs::run_extract({.kind = nordend::fs::TransferKind::copy,
                                             .source = dir.path / "basic.zip",
                                             .names = {"notes.txt"},
                                             .destination = dir.path / "out",
                                             .force_copy = false,
                                             .from_archive = true},
                                            token, {});
        });
        wait_for_start(1);
        token.cancel();
        const nordend::fs::TransferResult result = extracted.get();
        CHECK(result.cancelled);
        CHECK(result.refused.empty());
        CHECK(fs::is_empty(dir.path / "out"));
    }
    CHECK(ended == 1);
    CHECK(std::chrono::steady_clock::now() - begun < 10s);

    nordend::archive::set_lister(list_in_process);
    CHECK(nordend::fs::archive_tree(dir.path / "basic.zip", nullptr)->failure() ==
          nordend::archive::Failure::none);
}

TEST_CASE("archive folders: what an archive holds, for Quick Look and the info pane") {
    TempDir dir;
    fs::copy_file(kArchives / "basic.zip", dir.path / "basic.zip");
    nordend::fs::forget_archive_trees();
    const std::shared_ptr<const nordend::fs::MimeDatabase> mime = nordend::fs::MimeDatabase::load();
    const nordend::preview::Archive held =
        nordend::preview::read_archive(dir.path / "basic.zip", mime, 2, {});
    CHECK(held.format == Format::zip);
    CHECK(held.failure == nordend::archive::Failure::none);
    CHECK(held.totals.files == 5);
    CHECK(held.totals.folders == 1);
    CHECK(held.totals.bytes == 13 + 12 + 8 + 12 + 5120);
    CHECK(held.top_count == 3);
    // Folders first, then by name; only as many as asked.
    REQUIRE(held.top.size() == 2);
    CHECK(held.top[0].name == "docs");
    CHECK(held.top[1].name == "a.txt");
    CHECK(mime->name(held.top[1].mime) == "text/plain");

    // The info pane's summary: the counts, no entries.
    const nordend::core::CancelToken token;
    const nordend::preview::Summary summary = nordend::preview::summarize(
        dir.path / "basic.zip", "application/zip", nordend::preview::Kind::archive, mime, token);
    REQUIRE(summary.archive.has_value());
    CHECK(summary.archive.value_or(nordend::preview::Archive{}).totals.files == 5);
    CHECK(summary.archive.value_or(nordend::preview::Archive{}).top.empty());

    // Encrypted entries are counted, never opened.
    fs::copy_file(kArchives / "aes.zip", dir.path / "aes.zip");
    CHECK(nordend::preview::read_archive(dir.path / "aes.zip", mime, 0, {}).totals.encrypted == 1);
    // Not an archive: said.
    dir.write("fake.zip", "not a zip at all");
    const nordend::preview::Archive fake =
        nordend::preview::read_archive(dir.path / "fake.zip", mime, 12, {});
    CHECK(fake.failure == nordend::archive::Failure::not_archive);
    CHECK(fake.top.empty());
}

TEST_CASE("archive folders: where a path goes into an archive") {
    TempDir dir;
    fs::copy_file(kArchives / "basic.zip", dir.path / "basic.zip");
    fs::create_directories(dir.path / "folder");
    const auto inside = nordend::fs::find_archive(dir.path / "basic.zip" / "docs" / "deep");
    REQUIRE(inside.has_value());
    CHECK(inside.value_or(nordend::fs::ArchiveLocation{}).archive == dir.path / "basic.zip");
    CHECK(inside.value_or(nordend::fs::ArchiveLocation{}).inner == "docs/deep");
    const auto top = nordend::fs::find_archive(dir.path / "basic.zip");
    REQUIRE(top.has_value());
    CHECK(top.value_or(nordend::fs::ArchiveLocation{}).inner.empty());
    CHECK_FALSE(nordend::fs::find_archive(dir.path / "folder").has_value());
    CHECK_FALSE(nordend::fs::find_archive(dir.path / "missing" / "x").has_value());
    CHECK_FALSE(nordend::fs::find_archive(dir.path / "basic.zip" / ".." / "x").has_value());
}

TEST_CASE("archive folders: the model shows a folder inside an archive, read from its tree") {
    Fixture f;
    f.open(f.dir.path / "basic.zip");
    CHECK_FALSE(f.model.error());
    CHECK(f.model.is_archive());
    CHECK(f.model.archive_format() == Format::zip);
    CHECK(f.names() == std::vector<std::string>{"a.txt", "città.txt", "docs/"});
    const nordend::archive::Entry* a = f.model.archive_entry("a.txt");
    REQUIRE(a != nullptr);
    CHECK(a->size == 13);
    // Types from the names only: nothing inside the archive is on disk to be looked at.
    const std::shared_ptr<const nordend::fs::MimeDatabase> mime = nordend::fs::MimeDatabase::load();
    const auto& entries = f.model.listing().entries();
    const auto text = std::ranges::find(entries, "a.txt", &nordend::fs::Entry::name);
    REQUIRE(text != entries.end());
    CHECK(mime->name(text->mime) == "text/plain");

    f.open(f.dir.path / "basic.zip" / "docs");
    CHECK(f.model.is_archive());
    CHECK(f.model.archive_location().inner == "docs");
    CHECK(f.names() ==
          std::vector<std::string>{"b.txt", std::string(120, 'n') + ".txt", "repeat.txt"});
    REQUIRE(f.model.archive_entry("b.txt") != nullptr);

    // Back to a real folder: an archive no more.
    f.open(f.dir.path);
    CHECK_FALSE(f.model.is_archive());
}

TEST_CASE("archive folders: what is not an archive, or not in it, says so") {
    Fixture f;
    f.open(f.dir.path / "notes.txt");
    CHECK(f.model.error());
    CHECK_FALSE(f.model.is_archive());
    CHECK(f.model.problem() == "not an archive Nordend reads");
    CHECK(f.model.listing().entries().empty());

    f.open(f.dir.path / "basic.zip" / "nowhere");
    CHECK(f.model.error());
    CHECK(f.model.problem() == "no such folder in the archive");
}

TEST_CASE("archive folders: Enter goes into an archive, where nothing is changed") {
    TempDir dir;
    fs::copy_file(kArchives / "basic.zip", dir.path / "basic.zip");
    nordend::fs::forget_archive_trees();
    EventLoop loop;
    WorkerPool pool{loop, 2};
    nordend::fs::DirectoryWatcher watcher{loop};
    nordend::views::Browser browser{loop,    pool,
                                    watcher, nordend::fs::MimeDatabase::load(),
                                    [] {},   [](nordend::ui::CursorShape /*shape*/) {}};
    browser.set_home_trash(dir.path / "Trash");
    std::vector<std::string> opened;
    std::optional<fs::path> opened_in;
    browser.set_open_handler([&opened, &opened_in](const fs::path& directory,
                                                   const std::vector<nordend::fs::Entry>& files) {
        opened_in = directory;
        for (const nordend::fs::Entry& file : files) {
            opened.push_back(file.name);
        }
    });
    const auto settle = [&] { return run_until(loop, [&] { return !browser.loading(); }); };
    const auto press = [&](xkb_keysym_t keysym, nordend::ui::Modifiers modifiers = {}) {
        nordend::ui::KeyEvent event;
        event.keysym = keysym;
        event.modifiers = modifiers;
        browser.key(event, nordend::views::Browser::Clock::now());
        REQUIRE(settle());
    };
    const auto shown = [&] { return browser.columns().focused_folder()->path(); };

    browser.go_to(dir.path, "basic.zip");
    REQUIRE(settle());
    press(XKB_KEY_Return);
    CHECK(opened.empty());
    CHECK(shown() == dir.path / "basic.zip");
    REQUIRE(browser.columns().focused_folder()->is_archive());

    // Changing anything is refused, with a word why; the archive is untouched.
    const auto size_before = fs::file_size(dir.path / "basic.zip");
    const auto time_before = fs::last_write_time(dir.path / "basic.zip");
    press(XKB_KEY_F2);
    CHECK(browser.status_bar().message() == "Nothing inside an archive can be changed");
    browser.status_bar().clear_message();
    browser.start_rename();
    CHECK(browser.status_bar().message() == "Nothing inside an archive can be changed");
    CHECK_FALSE(browser.name_editor().active());
    browser.status_bar().clear_message();
    browser.name_editor().start(browser.columns().focused_folder(),
                                std::vector<std::string>{"a.txt", "sub"}, false);
    browser.name_editor().confirm(true);
    CHECK(browser.status_bar().message() == "Nothing inside an archive can be changed");
    CHECK_FALSE(browser.name_editor().active());
    browser.status_bar().clear_message();
    browser.rename_entries({{.from = "a.txt", .to = "x.txt"}});
    CHECK(browser.status_bar().message() == "Nothing inside an archive can be changed");
    press(XKB_KEY_Delete);
    CHECK(browser.status_bar().message() == "Nothing inside an archive can be changed");
    press(XKB_KEY_n, {.ctrl = true, .shift = true});
    CHECK(browser.status_bar().message() == "Nothing inside an archive can be changed");
    CHECK(fs::file_size(dir.path / "basic.zip") == size_before);
    CHECK(fs::last_write_time(dir.path / "basic.zip") == time_before);

    const auto cursor = [&] {
        const nordend::fs::Entry* entry = browser.columns().focused_folder()->cursor_entry();
        return entry != nullptr ? entry->name : std::string{};
    };
    for (int i = 0; i < 5 && cursor() != "a.txt"; ++i) {
        press(XKB_KEY_Down);
    }
    REQUIRE(cursor() == "a.txt");
    // Ctrl+C takes it to be extracted; Ctrl+X still may not.
    press(XKB_KEY_c, {.ctrl = true});
    CHECK(browser.status_bar().message() == "Ctrl+V extracts “a.txt” where you want them");
    press(XKB_KEY_x, {.ctrl = true});
    CHECK(browser.status_bar().message() == "Nothing inside an archive can be changed");

    // Enter: extracted into a private folder first, then handed to another program from there.
    press(XKB_KEY_Return);
    REQUIRE(run_until(loop, [&] { return !opened.empty(); }));
    CHECK(opened == std::vector<std::string>{"a.txt"});
    REQUIRE(opened_in.has_value());
    const fs::path extracted = opened_in.value_or(fs::path{}) / "a.txt";
    CHECK(extracted.parent_path().parent_path() == nordend::fs::opened_files_folder());
    std::ifstream copy{extracted};
    std::string line;
    std::getline(copy, line);
    CHECK(line == "hello from a");
    CHECK((fs::status(extracted.parent_path()).permissions() & fs::perms::others_read) ==
          fs::perms::none);

    // Space shows it, read by the engine into memory: its text, as on disk.
    press(XKB_KEY_space);
    REQUIRE(browser.quick_look().is_open());
    REQUIRE(run_until(loop, [&] { return !browser.quick_look().loading(); }));
    const nordend::preview::Content* content = browser.quick_look().content();
    REQUIRE(content != nullptr);
    const auto* text = std::get_if<nordend::preview::Text>(content);
    REQUIRE(text != nullptr);
    REQUIRE(text->lines.size() == 1);
    CHECK(text->lines[0] == "hello from a");
}

TEST_CASE("archive folders: Quick Look shows what an archive holds, from outside") {
    TempDir dir;
    fs::copy_file(kArchives / "basic.zip", dir.path / "basic.zip");
    nordend::fs::forget_archive_trees();
    EventLoop loop;
    WorkerPool pool{loop, 2};
    nordend::fs::DirectoryWatcher watcher{loop};
    nordend::views::Browser browser{loop,    pool,
                                    watcher, nordend::fs::MimeDatabase::load(),
                                    [] {},   [](nordend::ui::CursorShape /*shape*/) {}};
    browser.set_home_trash(dir.path / "Trash");
    browser.go_to(dir.path, "basic.zip");
    REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
    nordend::ui::KeyEvent space;
    space.keysym = XKB_KEY_space;
    browser.key(space, nordend::views::Browser::Clock::now());
    REQUIRE(browser.quick_look().is_open());
    REQUIRE(run_until(loop, [&] { return !browser.quick_look().loading(); }));
    const nordend::preview::Content* content = browser.quick_look().content();
    REQUIRE(content != nullptr);
    const auto* held = std::get_if<nordend::preview::Archive>(content);
    REQUIRE(held != nullptr);
    CHECK(held->totals.files == 5);
    CHECK(held->top_count == 3);
    REQUIRE(held->top.size() == 3);
    CHECK(held->top[0].name == "docs");

    // Inside it, the status bar says which archive, and that nothing changes there.
    browser.go_to(dir.path / "basic.zip", "a.txt");
    REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
    REQUIRE(browser.columns().focused_folder()->is_archive());
    CHECK(nordend::views::status_of(*browser.columns().focused_folder()) ==
          "zip archive  ·  read-only  ·  3 items");
}

TEST_CASE("archive folders: Quick Look shows a picture from inside an archive") {
    TempDir dir;
    fs::copy_file(kArchives / "pictures.zip", dir.path / "pictures.zip");
    nordend::fs::forget_archive_trees();
    EventLoop loop;
    WorkerPool pool{loop, 2};
    nordend::fs::DirectoryWatcher watcher{loop};
    nordend::views::Browser browser{loop,    pool,
                                    watcher, nordend::fs::MimeDatabase::load(),
                                    [] {},   [](nordend::ui::CursorShape /*shape*/) {}};
    browser.set_home_trash(dir.path / "Trash");
    const auto settle = [&] { return run_until(loop, [&] { return !browser.loading(); }); };
    browser.go_to(dir.path / "pictures.zip", "blocks.png");
    REQUIRE(settle());
    nordend::ui::KeyEvent space;
    space.keysym = XKB_KEY_space;
    browser.key(space, nordend::views::Browser::Clock::now());
    REQUIRE(browser.quick_look().is_open());
    REQUIRE(run_until(loop, [&] { return !browser.quick_look().loading(); }));
    const nordend::preview::Content* content = browser.quick_look().content();
    REQUIRE(content != nullptr);
    const auto* picture = std::get_if<nordend::picture::Loaded>(content);
    REQUIRE(picture != nullptr);
    CHECK(picture->failure == nordend::picture::Failure::none);
    CHECK(picture->full_width == 48);
    CHECK(picture->full_height == 32);
}

namespace {

// A ustar header and data, enough for the model's tests.
std::string tar_member(std::string_view name, std::string_view data, bool broken = false) {
    std::string block(512, '\0');
    std::ranges::copy(name, block.begin());
    const auto octal = [&block](std::size_t at, std::size_t width, std::uint64_t value) {
        std::string text(width - 1, '0');
        for (std::size_t i = width - 1; i-- > 0 && value > 0; value >>= 3U) {
            text[i] = static_cast<char>('0' + (value & 7U));
        }
        std::ranges::copy(text, block.begin() + static_cast<std::ptrdiff_t>(at));
    };
    octal(100, 8, 0644);
    octal(124, 12, data.size());
    octal(136, 12, 1794744000);
    block[156] = '0';
    std::ranges::copy(std::string_view{"ustar\0"
                                       "00",
                                       8},
                      block.begin() + 257);
    std::ranges::fill(block.begin() + 148, block.begin() + 156, ' ');
    unsigned sum = broken ? 1U : 0U;
    for (const char c : block) {
        sum += static_cast<unsigned char>(c);
    }
    octal(148, 7, sum);
    std::string out = block + std::string{data};
    out.append((512 - (data.size() % 512)) % 512, '\0');
    return out;
}

}  // namespace

TEST_CASE("archive folders: an archive shown in part says why") {
    Fixture f;
    f.dir.write("evil.tar", tar_member("good.txt", "fine") + tar_member("../evil.txt", "no") +
                                tar_member("../../worse.txt", "no") + std::string(1024, '\0'));
    f.open(f.dir.path / "evil.tar");
    CHECK_FALSE(f.model.error());
    CHECK(f.names() == std::vector<std::string>{"good.txt"});
    CHECK(f.model.problem() == "2 entries with unsafe names left out");

    f.dir.write("broken.tar",
                tar_member("first.txt", "one") + tar_member("second.txt", "two", true));
    f.open(f.dir.path / "broken.tar");
    CHECK_FALSE(f.model.error());
    CHECK(f.names() == std::vector<std::string>{"first.txt"});
    CHECK(f.model.problem() == "damaged: a header is broken");
}

TEST_CASE("archive folders: total byte counts saturate instead of wrapping uint64_t") {
    Listing listing;
    listing.format = Format::zip;
    constexpr std::uint64_t kHalfPlus = (UINT64_MAX / 2U) + 100U;
    listing.entries = {item("a.bin", Type::file, kHalfPlus), item("b.bin", Type::file, kHalfPlus)};
    const ArchiveTree tree{listing, "", nullptr};
    CHECK(tree.totals().files == 2);
    CHECK(tree.totals().bytes == UINT64_MAX);
}

namespace {

std::string tar_long_member(std::string_view path) {
    const auto header = [](std::string_view name, std::size_t size, char flag) {
        std::string block(512, '\0');
        std::ranges::copy(name.substr(0, 99), block.begin());
        const auto octal = [&block](std::size_t at, std::size_t width, std::uint64_t value) {
            std::string text(width - 1, '0');
            for (std::size_t i = width - 1; i-- > 0 && value > 0; value >>= 3U) {
                text[i] = static_cast<char>('0' + (value & 7U));
            }
            std::ranges::copy(text, block.begin() + static_cast<std::ptrdiff_t>(at));
        };
        octal(100, 8, 0644);
        octal(124, 12, size);
        octal(136, 12, 0);
        block[156] = flag;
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
        return block;
    };
    std::string data{path};
    data.push_back('\0');
    data.append((512 - (data.size() % 512)) % 512, '\0');
    return header("././@LongLink", path.size() + 1, 'L') + data + header("f", 0, '0');
}

std::string make_zip(const std::vector<std::string>& paths) {
    const auto put16 = [](std::string& out, std::uint32_t value) {
        out.push_back(static_cast<char>(value & 0xFFU));
        out.push_back(static_cast<char>((value >> 8U) & 0xFFU));
    };
    const auto put32 = [&put16](std::string& out, std::uint32_t value) {
        put16(out, value & 0xFFFFU);
        put16(out, value >> 16U);
    };
    std::string zip;
    std::vector<std::uint32_t> locals;
    locals.reserve(paths.size());
    for (const std::string& name : paths) {
        locals.push_back(static_cast<std::uint32_t>(zip.size()));
        put32(zip, 0x04034B50);
        put16(zip, 20);
        put16(zip, 0x0800);
        put16(zip, 0);
        put16(zip, 0);
        put16(zip, 0x5B6F);
        put32(zip, 0);
        put32(zip, 0);
        put32(zip, 0);
        put16(zip, static_cast<std::uint32_t>(name.size()));
        put16(zip, 0);
        zip += name;
    }
    const auto directory = static_cast<std::uint32_t>(zip.size());
    for (std::size_t i = 0; i < paths.size(); ++i) {
        put32(zip, 0x02014B50);
        put16(zip, (3U << 8U) | 20U);
        put16(zip, 20);
        put16(zip, 0x0800);
        put16(zip, 0);
        put16(zip, 0);
        put16(zip, 0x5B6F);
        put32(zip, 0);
        put32(zip, 0);
        put32(zip, 0);
        put16(zip, static_cast<std::uint32_t>(paths[i].size()));
        put16(zip, 0);
        put16(zip, 0);
        put16(zip, 0);
        put16(zip, 0);
        put32(zip, 0100644U << 16U);
        put32(zip, locals[i]);
        zip += paths[i];
    }
    const auto directory_size = static_cast<std::uint32_t>(zip.size()) - directory;
    put32(zip, 0x06054B50);
    put16(zip, 0);
    put16(zip, 0);
    put16(zip, static_cast<std::uint32_t>(paths.size()));
    put16(zip, static_cast<std::uint32_t>(paths.size()));
    put32(zip, directory_size);
    put32(zip, directory);
    put16(zip, 0);
    return zip;
}

std::string nested_path(std::string_view first, std::size_t depth, std::string_view part = "d") {
    std::string path{first};
    for (std::size_t i = 1; i < depth; ++i) {
        path += '/';
        path += part;
    }
    path += "/f";
    return path;
}

}  // namespace

TEST_CASE("archive folders: very deep paths and too many implied folders fail as too_large") {
    TempDir dir;
    nordend::fs::forget_archive_trees();

    // 400 entries with distinct top folders and ~4090-byte paths (depth ~2045): tar and zip.
    {
        std::vector<std::string> paths;
        std::string tar;
        paths.reserve(400);
        for (int i = 0; i < 400; ++i) {
            std::string path = std::to_string(i) + "/";
            while (path.size() < 4090) {
                path += "a/";
            }
            path += "f";
            tar += tar_long_member(path);
            paths.push_back(std::move(path));
        }
        tar += std::string(1024, '\0');
        dir.write("deep.tar", tar);
        dir.write("deep.zip", make_zip(paths));

        for (const char* name : {"deep.tar", "deep.zip"}) {
            CAPTURE(name);
            const auto tree = nordend::fs::archive_tree(dir.path / name, nullptr);
            CHECK(tree->failure() == nordend::archive::Failure::too_large);
            CHECK_FALSE(tree->detail().empty());
            REQUIRE(tree->folder("") != nullptr);
            CHECK(tree->folder("")->empty());
            CHECK(tree->totals() == nordend::fs::ArchiveTotals{});
            CHECK(tree->memory_bytes() == 0);
        }
    }

    // 70,000 ordinary folders without directory entries (well within the 256 MiB tree budget).
    {
        Listing plain;
        plain.format = Format::zip;
        plain.entries.reserve(70'000);
        for (int i = 0; i < 70'000; ++i) {
            plain.entries.push_back(
                item("p" + std::to_string(i / 1000) + "/d" + std::to_string(i) + "/f.txt"));
        }
        const ArchiveTree ok{std::move(plain), "", nullptr};
        CHECK(ok.failure() == nordend::archive::Failure::none);
        CHECK(ok.totals().files == 70'000);
        CHECK(ok.totals().folders == 70'070);
        CHECK(ok.memory_bytes() > 0);
    }

    // Explicit directory entries with ~4000-byte paths exceeding the 256 MiB tree budget.
    {
        std::string chain;
        while (chain.size() + 260 < 4000) {
            chain += std::string(250, 'a') + "/";
        }
        chain += std::string(4000 - chain.size() - 8, 'z');
        Listing dirs;
        dirs.format = Format::tar;
        dirs.entries.reserve(35'000);
        for (int i = 0; i < 35'000; ++i) {
            dirs.entries.push_back(item(chain + std::to_string(i) + "/", Type::directory, 0));
        }
        const ArchiveTree refused{std::move(dirs), "", nullptr};
        CHECK(refused.failure() == nordend::archive::Failure::too_large);
        CHECK_FALSE(refused.detail().empty());
        REQUIRE(refused.folder("") != nullptr);
        CHECK(refused.folder("")->empty());
        CHECK(refused.totals() == nordend::fs::ArchiveTotals{});
        CHECK(refused.memory_bytes() == 0);
    }

    // Synthesized folders within depth 256 exceeding the 256 MiB tree budget.
    {
        Listing wide;
        wide.format = Format::tar;
        wide.entries.reserve(700);
        const std::string segment(19, 'b');
        for (int i = 0; i < 700; ++i) {
            wide.entries.push_back(item(nested_path(std::to_string(i), 200, segment)));
        }
        const ArchiveTree refused{std::move(wide), "", nullptr};
        CHECK(refused.failure() == nordend::archive::Failure::too_large);
        CHECK_FALSE(refused.detail().empty());
        REQUIRE(refused.folder("") != nullptr);
        CHECK(refused.folder("")->empty());
        CHECK(refused.totals() == nordend::fs::ArchiveTotals{});
        CHECK(refused.memory_bytes() == 0);
    }

    // Deeper than usual (100 and 256 levels) still works; 257 is refused.
    {
        Listing ok_listing;
        ok_listing.format = Format::tar;
        const std::string deep100 = nested_path("top", 100);
        const std::string deep256 = nested_path("edge", 256);
        ok_listing.entries = {item(deep100), item(deep256)};
        const ArchiveTree ok{ok_listing, "", nullptr};
        CHECK(ok.failure() == nordend::archive::Failure::none);
        CHECK(ok.entry(deep100) != nullptr);
        CHECK(ok.entry(deep256) != nullptr);
        CHECK(ok.totals().files == 2);
        CHECK(ok.totals().folders == 356);

        Listing too_deep;
        too_deep.format = Format::tar;
        too_deep.entries = {item(nested_path("over", 257))};
        const ArchiveTree refused{too_deep, "", nullptr};
        CHECK(refused.failure() == nordend::archive::Failure::too_large);
        CHECK_FALSE(refused.detail().empty());
        REQUIRE(refused.folder("") != nullptr);
        CHECK(refused.folder("")->empty());
    }
}

TEST_CASE("archive folders: kept trees stay within the memory budget, keeping the newest") {
    struct LimitReset {
        LimitReset() = default;

        ~LimitReset() {
            nordend::fs::set_archive_tree_byte_limit(0);
            nordend::fs::forget_archive_trees();
        }

        LimitReset(const LimitReset&) = delete;
        LimitReset& operator=(const LimitReset&) = delete;
        LimitReset(LimitReset&&) = delete;
        LimitReset& operator=(LimitReset&&) = delete;
    } const reset;

    TempDir dir;
    nordend::fs::forget_archive_trees();
    const auto write_tar = [&](const char* name, int files) {
        std::string tar;
        for (int i = 0; i < files; ++i) {
            tar += tar_member("dir/file_" + std::to_string(i) + ".txt", "x");
        }
        tar += std::string(1024, '\0');
        dir.write(name, tar);
    };
    write_tar("a.tar", 20);
    write_tar("b.tar", 20);
    write_tar("c.tar", 20);

    const auto probe = nordend::fs::archive_tree(dir.path / "a.tar", nullptr);
    REQUIRE(probe->failure() == nordend::archive::Failure::none);
    const std::size_t one = probe->memory_bytes();
    REQUIRE(one > 0);
    nordend::fs::forget_archive_trees();

    // Budget fits two trees, not three: opening c.tar evicts a.tar while b.tar and c.tar stay.
    nordend::fs::set_archive_tree_byte_limit((one * 2) + (one / 2));
    const auto a1 = nordend::fs::archive_tree(dir.path / "a.tar", nullptr);
    const auto b1 = nordend::fs::archive_tree(dir.path / "b.tar", nullptr);
    CHECK(nordend::fs::archive_tree(dir.path / "a.tar", nullptr) == a1);
    CHECK(nordend::fs::archive_tree(dir.path / "b.tar", nullptr) == b1);
    const auto c1 = nordend::fs::archive_tree(dir.path / "c.tar", nullptr);
    CHECK(nordend::fs::archive_tree(dir.path / "b.tar", nullptr) == b1);
    CHECK(nordend::fs::archive_tree(dir.path / "c.tar", nullptr) == c1);
    CHECK(nordend::fs::archive_tree(dir.path / "a.tar", nullptr) != a1);  // evicted and rebuilt

    // Even when a single tree fills most of the budget, the newest stays kept.
    nordend::fs::forget_archive_trees();
    nordend::fs::set_archive_tree_byte_limit(one + (one / 4));
    const auto a2 = nordend::fs::archive_tree(dir.path / "a.tar", nullptr);
    const auto b2 = nordend::fs::archive_tree(dir.path / "b.tar", nullptr);
    CHECK(nordend::fs::archive_tree(dir.path / "b.tar", nullptr) == b2);
    CHECK(nordend::fs::archive_tree(dir.path / "a.tar", nullptr) != a2);
}
