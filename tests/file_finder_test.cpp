#include "nordend/views/file_finder.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <xkbcommon/xkbcommon-keysyms.h>
#include <xkbcommon/xkbcommon.h>

#include <doctest/doctest.h>

#include "nordend/core/event_loop.hpp"
#include "nordend/core/worker_pool.hpp"
#include "nordend/fs/directory_watcher.hpp"
#include "nordend/fs/mime.hpp"
#include "nordend/fs/walk.hpp"
#include "nordend/theme/palette.hpp"
#include "nordend/ui/geometry.hpp"
#include "nordend/ui/offscreen.hpp"
#include "nordend/ui/renderer.hpp"
#include "nordend/ui/seat.hpp"
#include "nordend/ui/text.hpp"
#include "nordend/views/browser.hpp"
#include "nordend/views/command_palette.hpp"
#include "nordend/views/fuzzy.hpp"
#include "temp_dir.hpp"

using nordend::core::CancelToken;
using nordend::core::EventLoop;
using nordend::core::WorkerPool;
using nordend::fs::PathBatch;
using nordend::fs::walk;
using nordend::fs::WalkOptions;
using nordend::fs::WalkResult;
using nordend::test::TempDir;
using nordend::ui::CursorShape;
using nordend::ui::KeyEvent;
using nordend::ui::Modifiers;
using nordend::views::better_rank;
using nordend::views::Browser;
using nordend::views::FileFinder;
using nordend::views::FoundFile;
using nordend::views::FuzzyQuery;
using nordend::views::match_paths;
using nordend::views::PathRank;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

namespace {

void touch(const fs::path& path) {
    fs::create_directories(path.parent_path());
    std::ofstream{path} << "x";
}

// a.txt, photos/{shot.orf, shot.orf.xmp, deep/deeper/far.orf}, notes/orf-list.txt, .hidden/
// secret.orf, .dotfile, link -> photos.
void make_tree(const fs::path& root) {
    touch(root / "a.txt");
    touch(root / "photos" / "shot.orf");
    touch(root / "photos" / "shot.orf.xmp");
    touch(root / "photos" / "deep" / "deeper" / "far.orf");
    touch(root / "notes" / "orf-list.txt");
    touch(root / ".hidden" / "secret.orf");
    touch(root / ".dotfile");
    fs::create_directory_symlink(root / "photos", root / "link");
}

struct Walked {
    std::vector<std::string> paths;
    std::vector<bool> directories;
    WalkResult result;
};

Walked walk_all(const fs::path& root, WalkOptions options, const CancelToken& token = {}) {
    Walked out;
    out.result = walk(root, options, token, [&out](const PathBatch& batch) {
        for (std::size_t i = 0; i < batch.size(); ++i) {
            out.paths.emplace_back(batch.path(i));
            out.directories.push_back(batch.directory(i));
        }
        return true;
    });
    return out;
}

std::size_t index_of(const std::vector<std::string>& paths, std::string_view path) {
    return static_cast<std::size_t>(std::ranges::find(paths, path) - paths.begin());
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

KeyEvent key(xkb_keysym_t keysym, Modifiers modifiers = {}, std::string text = {}) {
    KeyEvent event;
    event.keysym = keysym;
    event.modifiers = modifiers;
    event.text = std::move(text);
    return event;
}

constexpr Modifiers kCtrl{.ctrl = true};

}  // namespace

TEST_CASE("walk: breadth first, relative paths, no dotfiles, links listed not followed") {
    const TempDir dir;
    make_tree(dir.path);
    const Walked walked = walk_all(dir.path, {.batch = 2});
    CHECK(walked.result.entries == walked.paths.size());
    CHECK_FALSE(walked.result.truncated);
    std::vector<std::string> sorted = walked.paths;
    std::ranges::sort(sorted);
    CHECK(sorted == std::vector<std::string>{"a.txt", "link", "notes", "notes/orf-list.txt",
                                             "photos", "photos/deep", "photos/deep/deeper",
                                             "photos/deep/deeper/far.orf", "photos/shot.orf",
                                             "photos/shot.orf.xmp"});
    // The nearest first: every entry of a folder before those of its subfolders.
    CHECK(index_of(walked.paths, "a.txt") < index_of(walked.paths, "photos/shot.orf"));
    CHECK(index_of(walked.paths, "photos/shot.orf") < index_of(walked.paths, "photos/deep/deeper"));
    CHECK(walked.directories[index_of(walked.paths, "photos")]);
    CHECK_FALSE(walked.directories[index_of(walked.paths, "link")]);  // a link, not entered
    CHECK_FALSE(walked.directories[index_of(walked.paths, "a.txt")]);

    const Walked hidden = walk_all(dir.path, {.hidden = true});
    CHECK(std::ranges::find(hidden.paths, ".hidden/secret.orf") != hidden.paths.end());
    CHECK(std::ranges::find(hidden.paths, ".dotfile") != hidden.paths.end());
}

TEST_CASE("walk: stops at the limits, when cancelled, and on a missing folder") {
    const TempDir dir;
    make_tree(dir.path);
    const Walked few = walk_all(dir.path, {.max_entries = 3});
    CHECK(few.paths.size() == 3);
    CHECK(few.result.truncated);
    const Walked shallow = walk_all(dir.path, {.max_depth = 1});
    CHECK(std::ranges::find(shallow.paths, "photos/shot.orf") == shallow.paths.end());
    CHECK(std::ranges::find(shallow.paths, "photos") != shallow.paths.end());
    CancelToken token;
    token.cancel();
    const Walked cancelled = walk_all(dir.path, {}, token);
    CHECK(cancelled.result.cancelled);
    CHECK(cancelled.paths.empty());
    const Walked missing = walk_all(dir.path / "nothing", {});
    CHECK(missing.paths.empty());
    CHECK(missing.result.unreadable == 1);
}

TEST_CASE("fuzzy paths: a match in the name ranks above one across folders") {
    FuzzyQuery query{"orf"};
    const auto rank = [&query](std::string_view path) {
        const std::optional<PathRank> found = query.path_rank(path);
        REQUIRE(found);
        return found.value_or(PathRank{});
    };
    CHECK(better_rank(rank("photos/shot.orf"), rank("orf-notes/list.txt")));
    CHECK(better_rank(rank("x/y/z/far.orf"), rank("orfanage/a.txt")));
    CHECK(rank("orfanage/a.txt").tier == PathRank::Tier::folders);
    CHECK_FALSE(query.path_rank("photos/a.txt"));
    // Highlighted in the name when it matches there.
    CHECK(query.path_positions("orf/shot.orf") == std::vector<std::size_t>{9, 10, 11});
    CHECK(query.path_positions("orf/notes.txt") == std::vector<std::size_t>{0, 1, 2});
}

TEST_CASE("fuzzy paths: the name as typed, then shallower, then scattered (issue #25)") {
    const auto tier = [](std::string_view query, std::string_view path) {
        const std::optional<PathRank> found = FuzzyQuery{query}.path_rank(path);
        REQUIRE(found);
        return found.value_or(PathRank{}).tier;
    };
    CHECK(tier("swap", "usr/share/doc/SWAP") == PathRank::Tier::equal);  // any case
    CHECK(tier("swap", "swapfile") == PathRank::Tier::prefix);
    CHECK(tier("apfil", "swapfile") == PathRank::Tier::contains);
    CHECK(tier("apfil", "usr/include/app-filter.h") == PathRank::Tier::scattered);
    CHECK(tier("usr swap", "usr/bin/swapon") ==
          PathRank::Tier::folders);  // the weakest term decides

    // stradus64's searches from /: /swapfile is the shallowest of the names starting with
    // "swap", and a contiguous "apfil" beats letters at word starts, however many of those.
    auto batch = std::make_shared<PathBatch>();
    for (const char* path : {"usr/include/linux/swap.h", "usr/bin/swapon", "swapfile",
                             "usr/share/man/man8/swapon.8.gz", "usr/share/doc/SWAP"}) {
        batch->add(path, false);
    }
    for (int i = 0; i < 300; ++i) {
        batch->add(std::format("usr/x86_64-w64-mingw32/lib/api-ms-win-core-file-l{}-1-0.def", i),
                   false);
    }
    batch->add("usr/include/app-filter.h", false);
    const std::vector<std::shared_ptr<const PathBatch>> batches{batch};
    const std::vector<FoundFile> swap = match_paths(batches, "swap", 200, {});
    REQUIRE(swap.size() >= 4);
    CHECK(swap[0].path == "usr/share/doc/SWAP");  // the name is the query
    CHECK(swap[1].path == "swapfile");            // then the shallowest that starts with it
    CHECK(swap[2].path == "usr/bin/swapon");
    const std::vector<FoundFile> apfil = match_paths(batches, "apfil", 200, {});
    REQUIRE_FALSE(apfil.empty());
    CHECK(apfil[0].path == "swapfile");
}

TEST_CASE("fuzzy: terms split at spaces, all needed, in any order (issue #25)") {
    CHECK(FuzzyQuery{"monte rosa"}.score("Monte Rosa"));
    CHECK(FuzzyQuery{"monte rosa"}.score("MonteRosa"));
    CHECK(FuzzyQuery{"rosa monte"}.score("Monte Rosa"));          // any order
    CHECK(FuzzyQuery{"  ga   st "}.score("star Games"));          // spaces anywhere, any number
    CHECK_FALSE(FuzzyQuery{"monte bianco"}.score("Monte Rosa"));  // every term is needed
    CHECK(FuzzyQuery{"   "}.empty());
    // The positions: every term's, each once, ascending.
    CHECK(FuzzyQuery{"ga st"}.positions("star Games") == std::vector<std::size_t>{0, 1, 5, 6});
    CHECK(FuzzyQuery{"st sta"}.positions("star") == std::vector<std::size_t>{0, 1, 2});
    // In a path: each term in the name when it can be.
    CHECK(FuzzyQuery{"ga st"}.path_positions("Games/star.png") ==
          std::vector<std::size_t>{0, 1, 6, 7});
    const std::optional<PathRank> games = FuzzyQuery{"ga st"}.path_rank("Games/star.png");
    REQUIRE(games);
    CHECK(games.value_or(PathRank{}).tier == PathRank::Tier::folders);  // "ga" needs the folder
}

TEST_CASE("fuzzy paths: glob patterns match names, mix with fuzzy terms, and sort by depth") {
    // Pure glob: case-insensitive whole-name match.
    FuzzyQuery xlsx{"*.xlsx"};
    CHECK(xlsx.path_rank("a/b.xlsx"));
    CHECK(xlsx.path_rank("B.XLSX"));
    CHECK_FALSE(xlsx.path_rank("my_xlsx.pdf"));
    CHECK_FALSE(xlsx.path_rank("x.xlsx.bak"));
    CHECK(xlsx.path_positions("a/b.xlsx").empty());
    CHECK(xlsx.path_positions("my_xlsx.pdf").empty());

    // Mixed fuzzy + glob: both terms required, word order does not matter.
    FuzzyQuery mixed_a{"faktura *.pdf"};
    FuzzyQuery mixed_b{"*.pdf faktura"};
    const std::optional<PathRank> r_a = mixed_a.path_rank("2026/faktura_01.pdf");
    const std::optional<PathRank> r_b = mixed_b.path_rank("2026/faktura_01.pdf");
    REQUIRE(r_a);
    REQUIRE(r_b);
    CHECK(r_a == r_b);
    CHECK(r_a.value_or(PathRank{}).tier == PathRank::Tier::prefix);
    const std::optional<PathRank> folder_hit = mixed_a.path_rank("faktura/2026/doc.pdf");
    REQUIRE(folder_hit);
    CHECK(folder_hit.value_or(PathRank{}).tier == PathRank::Tier::folders);
    CHECK(better_rank(r_a.value_or(PathRank{}), folder_hit.value_or(PathRank{})));
    CHECK_FALSE(mixed_a.path_rank("2026/faktura_01.txt"));
    CHECK_FALSE(mixed_a.path_rank("2026/other.pdf"));
    CHECK_FALSE(mixed_b.path_rank("2026/faktura_01.txt"));
    // Glob does not degrade tier when the fuzzy term equals the name.
    const std::optional<PathRank> exact_with_glob = FuzzyQuery{"faktura f*"}.path_rank("a/faktura");
    REQUIRE(exact_with_glob);
    CHECK(exact_with_glob.value_or(PathRank{}).tier == PathRank::Tier::equal);
    // Positions highlight fuzzy terms only, and stay empty when the glob fails.
    CHECK(mixed_a.path_positions("2026/faktura_01.pdf") ==
          std::vector<std::size_t>{5, 6, 7, 8, 9, 10, 11});
    CHECK(mixed_a.path_positions("2026/faktura_01.txt").empty());

    // '?' and '[ab]*' (and POSIX classes with a wildcard).
    FuzzyQuery qmark{"img_??.jpg"};
    CHECK(qmark.path_rank("a/img_01.jpg"));
    CHECK(qmark.path_rank("a/IMG_99.JPG"));
    CHECK_FALSE(qmark.path_rank("a/img_1.jpg"));
    CHECK_FALSE(qmark.path_rank("a/img_100.jpg"));
    FuzzyQuery brackets{"[ab]*"};
    CHECK(brackets.path_rank("a/alpha.txt"));
    CHECK(brackets.path_rank("a/Beta.txt"));
    CHECK_FALSE(brackets.path_rank("a/gamma.txt"));
    FuzzyQuery posix_class{"[[:digit:]]*.txt"};
    CHECK(posix_class.path_rank("a/123_report.txt"));
    CHECK_FALSE(posix_class.path_rank("a/abc_report.txt"));

    // '[2024]' without '*' or '?' stays a literal fuzzy term.
    FuzzyQuery year{"[2024]"};
    CHECK(year.path_rank("docs/[2024]_notes.txt"));
    CHECK_FALSE(year.path_rank("2"));
    CHECK(year.path_positions("docs/[2024]_notes.txt") ==
          std::vector<std::size_t>{5, 6, 7, 8, 9, 10});
    FuzzyQuery year_pdf{"[2024] *.pdf"};
    CHECK(year_pdf.path_rank("docs/[2024]_report.pdf"));
    CHECK_FALSE(year_pdf.path_rank("docs/[2024]_report.txt"));

    // Unclosed '[' in a glob stays a glob: fnmatch treats '[' literally.
    FuzzyQuery unclosed_glob{"foto[*"};
    CHECK(unclosed_glob.path_rank("a/foto[1.jpg"));
    CHECK_FALSE(unclosed_glob.path_rank("a/foto1.jpg"));
    // Unclosed '[' without '*' or '?' stays a plain fuzzy term.
    FuzzyQuery unclosed_fuzzy{"[2024"};
    CHECK(unclosed_fuzzy.path_rank("docs/[2024_notes.txt"));
    CHECK_FALSE(unclosed_fuzzy.path_rank("2"));

    // Glob applies to the filename only, never across folder separators.
    FuzzyQuery with_slash{"dir*/x"};
    CHECK_FALSE(with_slash.path_rank("dir1/x"));
    CHECK_FALSE(with_slash.path_rank("dir_a/sub/x"));

    // Edge cases: bare "*", embedded NUL in the name, UTF-8 pattern, and long path >
    // kFuzzyMaxLength.
    FuzzyQuery star{"*"};
    CHECK(star.path_rank("top.txt"));
    CHECK(star.path_rank("a/b/c.txt"));
    CHECK(star.path_positions("top.txt").empty());
    CHECK(star.path_positions("a/b/c.txt").empty());
    const std::string_view nul_name{"a/b\0.xlsx", 9};
    CHECK_FALSE(xlsx.path_rank(nul_name));
    CHECK_FALSE(FuzzyQuery{"b*"}.path_rank(nul_name));
    CHECK(xlsx.path_positions(nul_name).empty());
    FuzzyQuery utf8{"*żółć*.pdf"};
    CHECK(utf8.path_rank("a/raport_żółć_2026.PDF"));
    CHECK(utf8.path_rank("a/RAPORT_ŻÓŁĆ_2026.pdf"));
    CHECK_FALSE(utf8.path_rank("a/raport_zolc_2026.pdf"));
    CHECK(FuzzyQuery{"k?t.jpg"}.path_rank("a/kąt.jpg"));
    CHECK(FuzzyQuery{"łódź"}.path_rank("a/ŁÓDŹ.jpg"));
    CHECK(FuzzyQuery{"łódź"}.path_rank("a/ŁÓDŹ").value_or(PathRank{}).tier ==
          PathRank::Tier::equal);
    CHECK(FuzzyQuery{"łódź"}.path_positions("a/ŁÓDŹ.jpg") ==
          std::vector<std::size_t>{2, 3, 4, 5, 6, 7, 8});
    CHECK(FuzzyQuery{"caf"}.path_rank(std::string{"a/CAF\xFF"} + "e.txt"));
    const std::string long_path =
        std::string(nordend::views::kFuzzyMaxLength + 64, 'a') + "/b.xlsx";
    CHECK(xlsx.path_rank(long_path));
    CHECK(FuzzyQuery{"b.xlsx"}.path_rank(long_path));

    // Pure glob ordering: shallower paths first, then shorter path, then lexicographical.
    auto batch = std::make_shared<PathBatch>();
    for (const char* path : {"a/b/c.xlsx", "a/long.xlsx", "top.xlsx", "a/x.xlsx", "my_xlsx.pdf",
                             "a/b/B.XLSX", "x.xlsx.bak"}) {
        batch->add(path, false);
    }
    const std::vector<std::shared_ptr<const PathBatch>> batches{batch};
    const std::vector<FoundFile> found = match_paths(batches, "*.xlsx", 20, {});
    std::vector<std::string> got;
    got.reserve(found.size());
    for (const FoundFile& item : found) {
        got.push_back(item.path);
    }
    CHECK(got == std::vector<std::string>{"top.xlsx", "a/x.xlsx", "a/long.xlsx", "a/b/B.XLSX",
                                          "a/b/c.xlsx"});

    // Full heap with equal rank and equal path length keeps the lexicographically first entries
    // regardless of batch order.
    auto batch_hi = std::make_shared<PathBatch>();
    for (const char* path : {"d/img_06.orf", "d/img_05.orf", "d/img_04.orf"}) {
        batch_hi->add(path, false);
    }
    auto batch_lo = std::make_shared<PathBatch>();
    for (const char* path : {"d/img_03.orf", "d/img_02.orf", "d/img_01.orf"}) {
        batch_lo->add(path, false);
    }
    const auto paths_of = [](const std::vector<FoundFile>& items) {
        std::vector<std::string> out;
        out.reserve(items.size());
        for (const FoundFile& item : items) {
            out.push_back(item.path);
        }
        return out;
    };
    const std::vector<std::string> expected{"d/img_01.orf", "d/img_02.orf", "d/img_03.orf"};
    CHECK(paths_of(match_paths({batch_hi, batch_lo}, "*.orf", 3, {})) == expected);
    CHECK(paths_of(match_paths({batch_lo, batch_hi}, "*.orf", 3, {})) == expected);
}

TEST_CASE("match_paths: the best few, ordered, the shorter first among equals") {
    auto batch = std::make_shared<PathBatch>();
    for (const char* path : {"orf-notes/list.txt", "photos/deep/deeper/far.orf", "photos/shot.orf",
                             "a.txt", "shot.orf"}) {
        batch->add(path, false);
    }
    const std::vector<std::shared_ptr<const PathBatch>> batches{batch};
    const std::vector<FoundFile> found = match_paths(batches, "orf", 10, {});
    REQUIRE(found.size() == 4);
    CHECK(found.back().path == "orf-notes/list.txt");  // only across the folders
    const std::vector<FoundFile> two = match_paths(batches, "orf", 2, {});
    REQUIRE(two.size() == 2);
    CHECK(two[0].path == found[0].path);
    CHECK(two[1].path == found[1].path);
    CancelToken token;
    token.cancel();
    CHECK(match_paths(batches, "orf", 10, token).empty());
}

TEST_CASE("file finder: lists once, a query typed at once is answered, the nearest when empty") {
    const TempDir dir;
    make_tree(dir.path);
    EventLoop loop;
    WorkerPool pool{loop, 2};
    int changes = 0;
    FileFinder finder{pool, [&changes] { ++changes; }, {.batch = 2}};
    finder.start(dir.path, false);
    finder.set_query("far");  // before anything is listed
    REQUIRE(run_until(loop, [&] { return !finder.scanning() && !finder.matching(); }));
    CHECK(changes > 0);
    REQUIRE_FALSE(finder.results().empty());
    CHECK(finder.results().front().path == "photos/deep/deeper/far.orf");
    CHECK(finder.entries() == 10);
    CHECK(finder.status() == "10 items");

    finder.set_query("shot");
    REQUIRE(run_until(loop, [&] { return !finder.matching(); }));
    REQUIRE(finder.results().size() == 2);
    CHECK(finder.results().front().path == "photos/shot.orf");  // the shorter first

    finder.set_query(" ");  // nothing to match: the nearest
    CHECK(finder.results().size() == 10);
    CHECK(finder.results().front().path.find('/') == std::string::npos);
    CHECK(finder.bytes() > 0);
}

TEST_CASE("file finder: changing the query keeps previous results until the new match finishes") {
    const TempDir dir;
    make_tree(dir.path);
    EventLoop loop;
    WorkerPool pool{loop, 2};
    std::vector<std::size_t> observed_sizes;
    FileFinder* finder_ptr = nullptr;
    FileFinder finder{pool,
                      [&] {
                          if (finder_ptr != nullptr) {
                              observed_sizes.push_back(finder_ptr->results().size());
                          }
                      },
                      {.batch = 2}};
    finder_ptr = &finder;
    finder.start(dir.path, false);
    REQUIRE(run_until(loop, [&] { return !finder.scanning() && !finder.matching(); }));
    REQUIRE(finder.results().size() == 10);
    const std::vector<FoundFile> nearest = finder.results();

    observed_sizes.clear();
    finder.set_query("orf");
    CHECK(finder.matching());
    CHECK(finder.results() == nearest);
    CHECK(observed_sizes.empty());
    REQUIRE(run_until(loop, [&] { return !finder.matching(); }));
    CHECK(observed_sizes == std::vector<std::size_t>{4});
    const std::vector<FoundFile> orf_results = finder.results();
    REQUIRE(orf_results.size() == 4);

    // A query with no matches also keeps the previous list until all shares finish.
    observed_sizes.clear();
    finder.set_query("zzz-no-match");
    CHECK(finder.matching());
    CHECK(finder.results() == orf_results);
    CHECK(observed_sizes.empty());
    REQUIRE(run_until(loop, [&] { return !finder.matching(); }));
    CHECK(observed_sizes == std::vector<std::size_t>{0});
    CHECK(finder.results().empty());

    // Clearing the query refills the nearest immediately.
    observed_sizes.clear();
    finder.set_query("");
    CHECK_FALSE(finder.matching());
    CHECK_FALSE(finder.replacing());
    CHECK(finder.results().size() == 10);
    CHECK(observed_sizes == std::vector<std::size_t>{10});

    // Rapid consecutive queries cancel the earlier generation without leaking its results or
    // clearing the visible list in between.
    observed_sizes.clear();
    finder.set_query("shot");
    CHECK(finder.replacing());
    finder.set_query("far");
    CHECK(finder.replacing());
    CHECK(finder.results().size() == 10);
    CHECK(observed_sizes.empty());
    REQUIRE(run_until(loop, [&] { return !finder.matching(); }));
    CHECK_FALSE(finder.replacing());
    CHECK(observed_sizes == std::vector<std::size_t>{1});
    REQUIRE(finder.results().size() == 1);
    CHECK(finder.results().front().path == "photos/deep/deeper/far.orf");
}

TEST_CASE("file finder: query replacement during an active scan keeps late batches and finishes") {
    const TempDir dir;
    for (int i = 0; i < 40; ++i) {
        touch(dir.path / std::format("item_{:02}.txt", i));
    }
    touch(dir.path / "sub" / "needle.orf");
    EventLoop loop;
    WorkerPool pool{loop, 2};
    FileFinder* finder_ptr = nullptr;
    bool queried = false;
    bool saw_empty_while_replacing = false;
    FileFinder finder{pool,
                      [&] {
                          if (finder_ptr == nullptr) {
                              return;
                          }
                          if (!queried && !finder_ptr->results().empty()) {
                              queried = true;
                              finder_ptr->set_query("needle");
                          } else if (finder_ptr->replacing() && finder_ptr->results().empty()) {
                              saw_empty_while_replacing = true;
                          }
                      },
                      {.batch = 2}};
    finder_ptr = &finder;
    finder.start(dir.path, false);
    REQUIRE(run_until(loop, [&] { return !finder.scanning() && !finder.matching(); }));
    CHECK(queried);
    CHECK_FALSE(saw_empty_while_replacing);
    CHECK_FALSE(finder.replacing());
    REQUIRE(finder.results().size() == 1);
    CHECK(finder.results().front().path == "sub/needle.orf");
}

namespace {

// Two folders: a/{one.txt, photos/{shot.orf, deep/far.orf}}, in the grid at a.
struct Fixture {
    TempDir dir;
    fs::path a = dir.path / "a";
    EventLoop loop;
    WorkerPool pool{loop, 2};
    nordend::fs::DirectoryWatcher watcher{loop};
    Browser browser{loop,    pool,
                    watcher, nordend::fs::MimeDatabase::load(),
                    [] {},   [](CursorShape /*shape*/) {}};

    Fixture() {
        touch(a / "one.txt");
        touch(a / "photos" / "shot.orf");
        touch(a / "photos" / "deep" / "far.orf");
        browser.set_home_trash(dir.path / "Trash");
        browser.open(a);
        REQUIRE(settle());
        browser.set_mode(Browser::Mode::grid);
        REQUIRE(settle());
        REQUIRE(browser.mode() == Browser::Mode::grid);
    }

    bool settle() {
        return run_until(loop, [this] { return !browser.loading(); });
    }

    bool press(const KeyEvent& event) { return browser.key(event, Browser::Clock::now()); }

    // Ctrl+F, query typed, the list filled.
    void find(const std::string& query) {
        REQUIRE(press(key(XKB_KEY_f, kCtrl)));
        REQUIRE(browser.command_palette().external());
        REQUIRE(browser.file_finder() != nullptr);
        browser.command_palette().set_query(query);
        REQUIRE(run_until(loop, [this] {
            const FileFinder* finder = browser.file_finder();
            return finder != nullptr && !finder->scanning() && !finder->matching();
        }));
    }

    // The settle_found() that draw() would run, until the file is shown.
    bool shown(const std::string& name) {
        return run_until(loop, [this, &name] {
            browser.settle_found(Browser::Clock::now());
            const std::shared_ptr<nordend::views::Folder> folder = browser.grid().folder();
            return folder && folder->cursor_entry() != nullptr &&
                   folder->cursor_entry()->name == name;
        });
    }
};

}  // namespace

TEST_CASE("find files: Ctrl+F lists the folder, Enter shows the file in the view") {
    Fixture f;
    f.find("far");
    const auto& palette = f.browser.command_palette();
    REQUIRE_FALSE(palette.shown().empty());
    CHECK(palette.items()[palette.shown().front()].label == "photos/deep/far.orf");
    CHECK(palette.items().front().path);
    CHECK(palette.status() == "5 items");
    f.press(key(XKB_KEY_Return));
    CHECK_FALSE(palette.is_open());
    CHECK(f.browser.file_finder() == nullptr);  // let go once closed
    REQUIRE(f.shown("far.orf"));
    CHECK(f.browser.grid().folder()->path() == f.a / "photos" / "deep");
    CHECK(f.browser.mode() == Browser::Mode::grid);
}

TEST_CASE("find files: Space is a space in the field, Quick Look in the list (issue #25)") {
    Fixture f;
    f.find("shot");
    const auto& palette = f.browser.command_palette();
    // Typing: a space in the query.
    f.press(key(XKB_KEY_space, {}, " "));
    REQUIRE(palette.is_open());
    CHECK(palette.query() == "shot ");
    CHECK_FALSE(palette.in_list());
    // Down moves into the list; Shift or Ctrl alone leave it there.
    f.press(key(XKB_KEY_Down));
    CHECK(palette.in_list());
    f.press(key(XKB_KEY_Shift_L, {.shift = true}));
    CHECK(palette.in_list());
    // Shift+Space is always a space, and back to the field.
    f.press(key(XKB_KEY_space, {.shift = true}, " "));
    CHECK(palette.query() == "shot  ");
    CHECK_FALSE(palette.in_list());
    // So is typing.
    f.press(key(XKB_KEY_Up));
    CHECK(palette.in_list());
    f.press(key(XKB_KEY_BackSpace));
    CHECK(palette.query() == "shot ");
    CHECK_FALSE(palette.in_list());
    // In the list, Space shows the highlighted file in Quick Look (once the query's results are
    // in).
    REQUIRE(run_until(f.loop, [&f] {
        const FileFinder* finder = f.browser.file_finder();
        return finder != nullptr && !finder->matching() &&
               !f.browser.command_palette().shown().empty();
    }));
    f.press(key(XKB_KEY_Down));
    f.press(key(XKB_KEY_Up));
    f.press(key(XKB_KEY_space, {}, " "));
    CHECK_FALSE(palette.is_open());
    REQUIRE(f.shown("shot.orf"));
    REQUIRE(run_until(f.loop, [&f] {
        f.browser.settle_found(Browser::Clock::now());
        return f.browser.quick_look().is_open();
    }));
    f.browser.quick_look().close();

    f.find("deep");
    REQUIRE_FALSE(palette.shown().empty());
    CHECK(palette.items()[palette.shown().front()].keys == "Folder");
}

TEST_CASE("find files: Ctrl+F again closes, Ctrl+K switches, the palette offers it") {
    Fixture f;
    REQUIRE(f.press(key(XKB_KEY_f, kCtrl)));
    REQUIRE(f.browser.command_palette().external());
    f.press(key(XKB_KEY_k, kCtrl));
    CHECK(f.browser.command_palette().is_open());
    CHECK_FALSE(f.browser.command_palette().external());
    CHECK(f.browser.file_finder() == nullptr);
    f.press(key(XKB_KEY_f, kCtrl));
    CHECK(f.browser.command_palette().external());
    f.press(key(XKB_KEY_f, kCtrl));
    CHECK_FALSE(f.browser.command_palette().is_open());
    // Ctrl+S switches to a name pattern and back; the paths found go.
    f.press(key(XKB_KEY_f, kCtrl));
    f.press(key(XKB_KEY_s, kCtrl));
    CHECK(f.browser.command_palette().external());
    CHECK(f.browser.file_finder() == nullptr);
    f.press(key(XKB_KEY_f, kCtrl));
    CHECK(f.browser.file_finder() != nullptr);
    f.press(key(XKB_KEY_Escape));
    // From the command palette, "Find Files…".
    f.browser.open_palette();
    f.browser.command_palette().set_query("find files");
    f.press(key(XKB_KEY_Return));
    CHECK(f.browser.command_palette().external());
    f.press(key(XKB_KEY_Escape));
    CHECK_FALSE(f.browser.command_palette().is_open());
}

TEST_CASE("find files: in the columns, the way down from the first column stays") {
    Fixture f;
    f.browser.set_mode(Browser::Mode::columns);
    REQUIRE(f.settle());
    f.find("far");
    f.press(key(XKB_KEY_Return));
    REQUIRE(run_until(f.loop, [&f] {
        const std::shared_ptr<nordend::views::Folder> folder = f.browser.columns().focused_folder();
        return folder && folder->path() == f.a / "photos" / "deep" &&
               folder->cursor_entry() != nullptr && folder->cursor_entry()->name == "far.orf";
    }));
    CHECK(f.browser.columns().column(0).folder().path() == f.a);
    CHECK(f.browser.columns().column_count() == 3);  // a, photos, deep
}

TEST_CASE("find files: palette keeps previous rows while the next keystroke matches") {
    Fixture f;
    f.find("orf");
    const auto& palette = f.browser.command_palette();
    REQUIRE(palette.shown().size() == 2);
    const std::string before = palette.items()[palette.shown().front()].label;

    f.browser.command_palette().set_query("far");
    REQUIRE(f.browser.file_finder() != nullptr);
    CHECK(f.browser.file_finder()->matching());
    REQUIRE(palette.shown().size() == 2);
    CHECK(palette.items()[palette.shown().front()].label == before);

    REQUIRE(run_until(f.loop, [&f] {
        const FileFinder* finder = f.browser.file_finder();
        return finder != nullptr && !finder->matching();
    }));
    REQUIRE(palette.shown().size() == 1);
    CHECK(palette.items()[palette.shown().front()].label == "photos/deep/far.orf");
}

TEST_CASE("find files: Enter during replacement waits and runs on the new first result") {
    Fixture f;
    f.find("shot");
    const auto& palette = f.browser.command_palette();
    REQUIRE(palette.shown().size() == 1);
    CHECK(palette.items()[palette.shown().front()].label == "photos/shot.orf");

    // Change query to "far" and press Enter before the new match completes.
    f.browser.command_palette().set_query("far");
    REQUIRE(f.browser.file_finder() != nullptr);
    REQUIRE(f.browser.file_finder()->replacing());
    f.press(key(XKB_KEY_Return));
    // Must not close or open the previous "shot.orf" row while replacing.
    CHECK(palette.is_open());

    // Once matching finishes, the deferred Enter runs on "photos/deep/far.orf".
    REQUIRE(run_until(f.loop, [&f] { return !f.browser.command_palette().is_open(); }));
    REQUIRE(f.shown("far.orf"));
    CHECK(f.browser.grid().folder()->path() == f.a / "photos" / "deep");

    // Enter pressed while replacing into a query with no matches does nothing once finished.
    f.find("shot");
    f.browser.command_palette().set_query("zzz-none");
    REQUIRE(f.browser.file_finder() != nullptr);
    REQUIRE(f.browser.file_finder()->replacing());
    f.press(key(XKB_KEY_Return));
    CHECK(palette.is_open());
    REQUIRE(run_until(f.loop, [&f] {
        const FileFinder* finder = f.browser.file_finder();
        return finder != nullptr && !finder->matching();
    }));
    CHECK(palette.is_open());
    CHECK(palette.shown().empty());
    f.press(key(XKB_KEY_Escape));
    CHECK_FALSE(palette.is_open());
}

TEST_CASE("command palette: Shift+Enter and Space wait while external results are pending") {
    int acted = 0;
    int opened = 0;
    int quick_looked = 0;
    nordend::views::CommandPalette palette{[] {}};
    palette.open_external("Find", [](const std::string&) {});
    const auto make_item = [](std::string id, int& act_target, int& open_target, int& ql_target) {
        return nordend::views::PaletteItem{.id = std::move(id),
                                           .label = "a.txt",
                                           .keys = {},
                                           .remember = false,
                                           .action = [&act_target] { ++act_target; },
                                           .path = true,
                                           .quick_look = [&ql_target] { ++ql_target; },
                                           .open = [&open_target] { ++open_target; }};
    };
    int old_acted = 0;
    int old_opened = 0;
    int old_ql = 0;
    palette.set_results({make_item("old", old_acted, old_opened, old_ql)}, "1 item");

    // Shift+Enter while pending must not run on "old", then runs open() on "new".
    palette.set_results_pending(true);
    palette.key(key(XKB_KEY_Return, {.shift = true}));
    CHECK(palette.is_open());
    CHECK(old_opened == 0);
    palette.set_results({make_item("old", old_acted, old_opened, old_ql)}, "Searching…", true);
    CHECK(palette.is_open());
    CHECK(old_opened == 0);
    palette.set_results({make_item("new", acted, opened, quick_looked)}, "1 item", false);
    CHECK_FALSE(palette.is_open());
    CHECK(old_acted == 0);
    CHECK(old_opened == 0);
    CHECK(acted == 0);
    CHECK(opened == 1);

    // Space in the list while pending runs quick_look() on the new first item.
    palette.open_external("Find", [](const std::string&) {});
    palette.set_results({make_item("old", old_acted, old_opened, old_ql)}, "1 item");
    palette.set_results_pending(true);
    palette.key(key(XKB_KEY_Down));
    palette.key(key(XKB_KEY_space, {}, " "));
    CHECK(palette.is_open());
    CHECK(old_ql == 0);
    palette.set_results({make_item("new", acted, opened, quick_looked)}, "1 item", false);
    CHECK_FALSE(palette.is_open());
    CHECK(old_ql == 0);
    CHECK(quick_looked == 1);

    // Clicking a stale row while results are pending is ignored (neither old nor new opens).
    constexpr std::int32_t width = 800;
    constexpr std::int32_t height = 600;
    std::unique_ptr<nordend::ui::Offscreen> gl;
    try {
        gl = std::make_unique<nordend::ui::Offscreen>(width, height);
    } catch (const std::runtime_error& error) {
        MESSAGE("no offscreen OpenGL: " << error.what());
        return;
    }
    nordend::ui::FontSystem fonts;
    nordend::ui::Renderer renderer{fonts};
    palette.open_external("Find", [](const std::string&) {});
    palette.set_results({make_item("old", old_acted, old_opened, old_ql)}, "1 item");
    renderer.begin_frame(width, height, 1.0F, {});
    palette.draw(renderer, {0.0F, 0.0F, width, height}, nordend::theme::Palette{});
    renderer.end_frame();
    const nordend::ui::Rect list = palette.list_bounds();
    REQUIRE_FALSE(list.empty());
    palette.set_results_pending(true);
    palette.pointer({.kind = nordend::ui::PointerEvent::Kind::press,
                     .x = list.x + 20.0F,
                     .y = list.y + 10.0F,
                     .button = nordend::ui::PointerButton::left,
                     .click_count = 1,
                     .modifiers = {}});
    CHECK(palette.is_open());
    CHECK(old_acted == 0);
    palette.set_results({make_item("new", acted, opened, quick_looked)}, "1 item", false);
    CHECK(palette.is_open());
    CHECK(old_acted == 0);
    CHECK(acted == 0);
}
