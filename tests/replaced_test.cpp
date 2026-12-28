#include <algorithm>
#include <cerrno>
#include <filesystem>
#include <format>
#include <fstream>
#include <linux/fs.h>
#include <set>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include <vector>

#include <doctest/doctest.h>

#include "nordend/fs/links.hpp"
#include "nordend/fs/transfer.hpp"
#include "nordend/fs/trash.hpp"
#include "nordend/views/undo.hpp"
#include "rename_probe.hpp"
#include "temp_dir.hpp"

using nordend::core::CancelToken;
using nordend::fs::Conflict;
using nordend::fs::KeptFile;
using nordend::fs::Resolution;
using nordend::fs::TransferCallbacks;
using nordend::fs::TransferKind;
using nordend::fs::TransferRequest;
using nordend::fs::TransferResult;
using nordend::test::RenameProbe;
using nordend::test::TempDir;
using nordend::views::FileOperation;
namespace fs = std::filesystem;

namespace {

using Names = std::vector<std::string>;

Names listing(const fs::path& directory) {
    Names names;
    std::error_code ignored;
    for (const fs::directory_entry& entry : fs::directory_iterator{directory, ignored}) {
        names.push_back(entry.path().filename().string());
    }
    std::ranges::sort(names);
    return names;
}

std::string read_file(const fs::path& file) {
    std::ifstream in{file};
    std::stringstream text;
    text << in.rdbuf();
    return text.str();
}

void make(const fs::path& file, const std::string& text) {
    fs::create_directories(file.parent_path());
    std::ofstream{file} << text;
}

// Everything the files under root hold.
std::set<std::string> contents(const fs::path& root) {
    std::set<std::string> found;
    for (const fs::directory_entry& entry : fs::recursive_directory_iterator{root}) {
        if (entry.is_regular_file()) {
            found.insert(read_file(entry.path()));
        }
    }
    return found;
}

// from/a.txt "new", to/a.txt "old", a trash of its own.
struct Tree {
    TempDir dir;
    fs::path from = dir.path / "from";
    fs::path to = dir.path / "to";
    fs::path trash = dir.path / "data/Trash";
    std::vector<Conflict> asked;
    Resolution answer{Resolution::replace};

    Tree() {
        make(from / "a.txt", "new");
        make(to / "a.txt", "old");
        fs::create_directories(trash.parent_path());
    }

    TransferCallbacks callbacks() {
        return {.progress = nullptr, .resolve = [this](const Conflict& conflict) {
                    asked.push_back(conflict);
                    return answer;
                }};
    }

    TransferRequest request(TransferKind kind, Names names = {"a.txt"}) const {
        return {.kind = kind,
                .source = from,
                .names = std::move(names),
                .destination = to,
                .trash = trash};
    }

    TransferResult run(const TransferRequest& request) {
        return nordend::fs::run_transfer(request, CancelToken{}, callbacks());
    }

    TransferResult swap(const std::vector<KeptFile>& kept) {
        return nordend::fs::run_swap({.kind = TransferKind::swap,
                                      .source = {},
                                      .names = {},
                                      .destination = {},
                                      .trash = trash,
                                      .kept = kept},
                                     CancelToken{}, callbacks());
    }

    // Undoes a move, or redoes one undone.
    TransferResult back(const TransferResult& moved, bool force_copy = false) {
        std::vector<TransferRequest> requests =
            nordend::views::move_back({.kind = FileOperation::Kind::move,
                                       .items = moved.items,
                                       .modes = {},
                                       .kept = moved.kept});
        REQUIRE(requests.size() == 1);
        requests.front().trash = trash;
        requests.front().force_copy = force_copy;
        return run(requests.front());
    }

    [[nodiscard]] std::vector<nordend::fs::TrashedItem> trashed() const {
        return nordend::fs::list_trash(
            {.home = trash, .tops = std::vector<fs::path>{}, .uid = geteuid()});
    }

    [[nodiscard]] Names files() const { return listing(trash / "files"); }

    [[nodiscard]] Names infos() const { return listing(trash / "info"); }
};

int no_exchange(const std::string& /*from*/, const std::string& /*to*/, unsigned flags) {
    return flags == RENAME_EXCHANGE ? EINVAL : 0;
}

// The three ways a file is put in the place of another.
struct Way {
    const char* name;
    TransferKind kind;
    bool force_copy;
};

constexpr Way kWays[] = {{"copy", TransferKind::copy, false},
                         {"move", TransferKind::move, false},
                         {"move between disks", TransferKind::move, true}};

// A mount table in which path's disk is of type.
fs::path mounted_as(const TempDir& dir, const fs::path& path, const std::string& type) {
    struct stat info{};
    REQUIRE(stat(path.c_str(), &info) == 0);
    return dir.write("mountinfo", std::format("30 1 {}:{} / / rw - {} source rw\n",
                                              major(info.st_dev), minor(info.st_dev), type));
}

}  // namespace

TEST_CASE("replaced: at every step both files are on the disk and the name is there") {
    for (const Way& way : kWays) {
        for (const bool exchanges : {true, false}) {
            CAPTURE(way.name);
            CAPTURE(exchanges);
            Tree t;
            int steps = 0;
            bool missing = false;
            const auto look = [&] {
                ++steps;
                const std::set<std::string> found = contents(t.dir.path);
                CHECK(found.contains("old"));
                CHECK(found.contains("new"));
                missing = missing || !fs::exists(t.to / "a.txt");
            };
            TransferRequest request = t.request(way.kind);
            request.force_copy = way.force_copy;
            TransferResult result;
            {
                RenameProbe probe;
                // Killed there, the disk would stay as it is before and after each rename.
                probe.before = [&](const std::string& from, const std::string& to, unsigned flags) {
                    look();
                    return exchanges ? 0 : no_exchange(from, to, flags);
                };
                probe.after = look;
                result = t.run(request);
            }
            CHECK(steps >= 4);
            CHECK(missing != exchanges);
            CHECK(result.errors.empty());
            CHECK(result.replaced == 0);
            CHECK(result.items.empty());
            CHECK(result.placed == Names{"a.txt"});
            REQUIRE(result.kept.size() == 1);
            CHECK(result.kept[0].from == t.from / "a.txt");
            CHECK(result.kept[0].to == t.to / "a.txt");
            CHECK(result.kept[0].trashed == t.trash / "files/a.txt");
            CHECK(read_file(t.to / "a.txt") == "new");
            CHECK(listing(t.to) == Names{"a.txt"});
            CHECK(read_file(t.trash / "files/a.txt") == "old");
            CHECK(t.infos() == Names{"a.txt.trashinfo"});
            CHECK(fs::exists(t.from / "a.txt") == (way.kind == TransferKind::copy));
            REQUIRE(t.asked.size() == 1);
            CHECK(t.asked[0].kept);
        }
    }
}

TEST_CASE("replaced: stopped between two steps, the trash shows the new file") {
    Tree t;
    RenameProbe probe;
    int renames = 0;
    probe.before = [&](const std::string&, const std::string&, unsigned) {
        if (++renames == 1) {  // the .trashinfo alone: not an item yet
            CHECK(t.infos() == Names{"a.txt.trashinfo"});
            CHECK(t.files().empty());
        } else if (renames == 2) {
            const auto items = t.trashed();
            CHECK(items.size() == 1);  // on a copier's thread: nothing may throw
            CHECK(std::ranges::all_of(items, [&](const auto& item) {
                return item.info.original == t.to / "a.txt" && read_file(item.path) == "new";
            }));
            CHECK(read_file(t.to / "a.txt") == "old");
        }
        return 0;
    };
    CHECK(t.run(t.request(TransferKind::copy)).errors.empty());
    CHECK(renames == 2);
}

TEST_CASE("replaced: a step that fails leaves both files where they were") {
    for (const Way& way : kWays) {
        for (const int failing : {1, 2}) {
            for (const bool exchanges : {true, false}) {
                CAPTURE(way.name);
                CAPTURE(failing);
                CAPTURE(exchanges);
                Tree t;
                TransferRequest request = t.request(way.kind);
                request.force_copy = way.force_copy;
                TransferResult result;
                {
                    RenameProbe probe;
                    int count = 0;
                    // Without exchange: into the trash, refused, back, then its own two steps.
                    const int stop = exchanges ? failing : failing + 3;
                    probe.before = [&](const std::string& from, const std::string& to,
                                       unsigned flags) {
                        if (++count == stop) {
                            return ENOSPC;
                        }
                        return exchanges ? 0 : no_exchange(from, to, flags);
                    };
                    result = t.run(request);
                }
                REQUIRE(result.errors.size() == 1);
                CHECK(result.errors[0].find("No space left") != std::string::npos);
                CHECK(result.kept.empty());
                CHECK(result.replaced == 0);
                CHECK(result.placed.empty());
                CHECK(read_file(t.to / "a.txt") == "old");
                CHECK(read_file(t.from / "a.txt") == "new");
                CHECK(listing(t.to) == Names{"a.txt"});
                CHECK(t.files().empty());
                CHECK(t.infos().empty());
            }
        }
    }

    // No room for the .trashinfo: a folder that cannot take it.
    Tree t;
    fs::create_directories(t.trash / "files");
    std::ofstream{t.trash / "info"} << "not a folder";
    const TransferResult result = t.run(t.request(TransferKind::move));
    CHECK(result.errors.size() == 1);
    CHECK(read_file(t.to / "a.txt") == "old");
    CHECK(read_file(t.from / "a.txt") == "new");
}

TEST_CASE("replaced: what is at the name when the files trade places is what is kept") {
    SUBCASE("changed since it was asked about") {
        Tree t;
        RenameProbe probe;
        probe.before = [&](const std::string&, const std::string&, unsigned flags) {
            if (flags == RENAME_EXCHANGE) {
                make(t.to / "a.txt", "newer");
            }
            return 0;
        };
        CHECK(t.run(t.request(TransferKind::copy)).kept.size() == 1);
        CHECK(read_file(t.trash / "files/a.txt") == "newer");
        CHECK(read_file(t.to / "a.txt") == "new");
    }
    SUBCASE("gone: a file placed as any other") {
        Tree t;
        RenameProbe probe;
        probe.before = [&](const std::string&, const std::string&, unsigned flags) {
            if (flags == RENAME_EXCHANGE) {
                fs::remove(t.to / "a.txt");
            }
            return 0;
        };
        const TransferResult result = t.run(t.request(TransferKind::copy));
        CHECK(result.errors.empty());
        CHECK(result.items.size() == 1);
        CHECK(result.kept.empty());
        CHECK(result.replaced == 0);
        CHECK(t.infos().empty());
        CHECK(read_file(t.to / "a.txt") == "new");
    }
    SUBCASE("a folder: left there, and the new file with it") {
        Tree t;
        RenameProbe probe;
        bool once = false;
        probe.before = [&](const std::string&, const std::string&, unsigned flags) {
            if (flags == RENAME_EXCHANGE && !std::exchange(once, true)) {
                fs::remove(t.to / "a.txt");
                make(t.to / "a.txt/mine.txt", "mine");
            }
            return 0;
        };
        const TransferResult result = t.run(t.request(TransferKind::move));
        CHECK(result.errors.size() == 1);
        CHECK(read_file(t.to / "a.txt/mine.txt") == "mine");
        CHECK(read_file(t.from / "a.txt") == "new");
        CHECK(t.files().empty());
        CHECK(t.infos().empty());
    }
}

TEST_CASE("replaced: a copy is undone and redone by trading places") {
    for (const bool exchanges : {true, false}) {
        CAPTURE(exchanges);
        Tree t;
        RenameProbe probe;
        if (!exchanges) {
            probe.before = no_exchange;
        }
        const TransferResult copied = t.run(t.request(TransferKind::copy));
        REQUIRE(copied.kept.size() == 1);

        const TransferResult undone = t.swap(copied.kept);
        CHECK(undone.errors.empty());
        REQUIRE(undone.kept.size() == 1);
        CHECK(read_file(t.to / "a.txt") == "old");
        CHECK(read_file(undone.kept[0].trashed) == "new");
        CHECK(t.files().size() == 1);
        CHECK(t.infos().size() == 1);

        const TransferResult redone = t.swap(undone.kept);
        REQUIRE(redone.kept.size() == 1);
        CHECK(read_file(t.to / "a.txt") == "new");
        CHECK(read_file(redone.kept[0].trashed) == "old");
        CHECK(t.asked.size() == 1);  // only the copy asked
        const auto items = t.trashed();
        REQUIRE(items.size() == 1);
        CHECK(items[0].info.original == t.to / "a.txt");
    }
}

TEST_CASE("replaced: a photo and its sidecars go back together, the old one's own stays") {
    Tree t;
    make(t.from / "P.ORF", "new photo");
    make(t.from / "P.ORF.xmp", "new edits");
    make(t.from / "P_01.ORF.xmp", "new duplicate");
    make(t.to / "P.ORF", "old photo");
    make(t.to / "P.ORF.xmp", "old edits");
    make(t.to / "P_02.ORF.xmp", "old duplicate");
    const Names both{"P.ORF", "P.ORF.xmp", "P_01.ORF.xmp", "P_02.ORF.xmp", "a.txt"};
    const Names before{"P.ORF", "P.ORF.xmp", "P_02.ORF.xmp", "a.txt"};

    SUBCASE("copied") {
        const TransferResult copied = t.run(t.request(TransferKind::copy, {"P.ORF"}));
        CHECK(copied.items.empty());
        REQUIRE(copied.kept.size() == 3);
        CHECK_FALSE(copied.kept[0].sidecar);
        CHECK(copied.kept[1].sidecar);
        CHECK(copied.kept[2].sidecar);
        CHECK(listing(t.to) == both);
        CHECK(t.files() == Names{"P.ORF", "P.ORF.xmp"});

        const TransferResult undone = t.swap(copied.kept);
        CHECK(undone.errors.empty());
        CHECK(listing(t.to) == before);
        CHECK(read_file(t.to / "P.ORF") == "old photo");
        CHECK(read_file(t.to / "P.ORF.xmp") == "old edits");
        CHECK(read_file(t.to / "P_02.ORF.xmp") == "old duplicate");
        CHECK(t.files() == Names{"P.ORF", "P.ORF.xmp", "P_01.ORF.xmp"});

        const TransferResult redone = t.swap(undone.kept);
        CHECK(redone.kept.size() == 3);
        CHECK(listing(t.to) == both);
        CHECK(read_file(t.to / "P.ORF.xmp") == "new edits");
        CHECK(read_file(t.to / "P_01.ORF.xmp") == "new duplicate");
        CHECK(t.files() == Names{"P.ORF", "P.ORF.xmp"});
    }
    SUBCASE("moved") {
        const TransferResult moved = t.run(t.request(TransferKind::move, {"P.ORF"}));
        REQUIRE(moved.kept.size() == 3);
        CHECK(listing(t.from) == Names{"a.txt"});

        const TransferResult undone = t.back(moved);
        CHECK(undone.errors.empty());
        CHECK(listing(t.from) == Names{"P.ORF", "P.ORF.xmp", "P_01.ORF.xmp", "a.txt"});
        CHECK(listing(t.to) == before);
        CHECK(read_file(t.to / "P.ORF.xmp") == "old edits");
        CHECK(read_file(t.from / "P.ORF.xmp") == "new edits");
        CHECK(t.files().empty());
        CHECK(t.infos().empty());
    }
    SUBCASE("only a sidecar replaced one") {
        fs::remove(t.to / "P.ORF");
        const TransferResult copied = t.run(t.request(TransferKind::copy, {"P.ORF"}));
        REQUIRE(copied.kept.size() == 3);
        CHECK(copied.kept[0].trashed.empty());
        CHECK(t.swap(copied.kept).errors.empty());
        CHECK(listing(t.to) == Names{"P.ORF.xmp", "P_02.ORF.xmp", "a.txt"});
        CHECK(read_file(t.to / "P.ORF.xmp") == "old edits");
        CHECK(t.files() == Names{"P.ORF", "P.ORF.xmp", "P_01.ORF.xmp"});
    }
}

TEST_CASE("replaced: a move is undone and redone, on one disk and between two") {
    for (const bool force_copy : {false, true}) {
        for (const bool exchanges : {true, false}) {
            CAPTURE(force_copy);
            CAPTURE(exchanges);
            Tree t;
            RenameProbe probe;
            probe.before = [&](const std::string& from, const std::string& to, unsigned flags) {
                const std::set<std::string> found = contents(t.dir.path);
                CHECK(found.contains("old"));
                CHECK(found.contains("new"));
                return exchanges ? 0 : no_exchange(from, to, flags);
            };
            TransferRequest request = t.request(TransferKind::move);
            request.force_copy = force_copy;
            const TransferResult moved = t.run(request);
            REQUIRE(moved.kept.size() == 1);

            const TransferResult undone = t.back(moved, force_copy);
            CHECK(undone.errors.empty());
            CHECK(read_file(t.from / "a.txt") == "new");
            CHECK(read_file(t.to / "a.txt") == "old");
            CHECK(t.files().empty());
            CHECK(t.infos().empty());
            REQUIRE(undone.kept.size() == 1);
            CHECK(undone.kept[0].there.inode != 0);

            const TransferResult redone = t.back(undone, force_copy);
            CHECK(redone.errors.empty());
            CHECK(read_file(t.to / "a.txt") == "new");
            CHECK(listing(t.from).empty());
            CHECK(read_file(t.trash / "files/a.txt") == "old");
            CHECK(t.asked.size() == 1);  // the redo replaces what the undo brought back

            CHECK(t.back(redone, force_copy).errors.empty());
            CHECK(read_file(t.from / "a.txt") == "new");
            CHECK(read_file(t.to / "a.txt") == "old");
        }
    }
}

TEST_CASE("replaced: files no longer in the trash are said, theirs stay") {
    for (const bool another : {false, true}) {
        CAPTURE(another);
        Tree t;
        const TransferResult copied = t.run(t.request(TransferKind::copy));
        fs::remove(t.trash / "files/a.txt");
        if (another) {  // the trash emptied, then another file of that name put there
            make(t.trash / "files/a.txt", "a stranger");
        }
        const TransferResult undone = t.swap(copied.kept);
        CHECK(undone.gone == 1);
        CHECK(undone.kept.empty());
        CHECK(read_file(t.to / "a.txt") == "new");

        Tree m;
        const TransferResult moved = m.run(m.request(TransferKind::move));
        fs::remove(m.trash / "files/a.txt");
        const TransferResult back = m.back(moved);
        CHECK(back.gone == 1);
        CHECK(back.errors.empty());
        CHECK(read_file(m.to / "a.txt") == "new");
        CHECK(listing(m.from).empty());
    }
}

TEST_CASE("replaced: a file changed since is asked about") {
    Tree t;
    const TransferResult copied = t.run(t.request(TransferKind::copy));
    make(t.to / "a.txt", "edited since");
    t.asked.clear();

    t.answer = Resolution::skip;
    CHECK(t.swap(copied.kept).kept.empty());
    REQUIRE(t.asked.size() == 1);
    CHECK(t.asked[0].kept);
    CHECK(read_file(t.to / "a.txt") == "edited since");

    SUBCASE("keep both") {
        t.answer = Resolution::keep_both;
        const TransferResult undone = t.swap(copied.kept);
        CHECK(undone.items.empty());
        CHECK(undone.brought_back == std::vector{t.to / "a 2.txt"});
        CHECK(read_file(t.to / "a 2.txt") == "old");
        CHECK(read_file(t.to / "a.txt") == "edited since");
        CHECK(t.infos().empty());
    }
    SUBCASE("replace") {
        t.answer = Resolution::replace;
        CHECK(t.swap(copied.kept).kept.size() == 1);
        CHECK(read_file(t.to / "a.txt") == "old");
        CHECK(read_file(t.trash / "files/a.txt") == "edited since");
    }
    SUBCASE("a redone move") {
        Tree m;
        const TransferResult undone = m.back(m.run(m.request(TransferKind::move)));
        make(m.to / "a.txt", "edited since");
        m.asked.clear();
        CHECK(m.back(undone).kept.size() == 1);
        CHECK(m.asked.size() == 1);
        CHECK(read_file(m.trash / "files/a.txt") == "edited since");
    }
}

TEST_CASE("replaced: no trash on that disk, the old one is gone and said to be") {
    Tree t;
    TransferRequest request = t.request(TransferKind::copy);
    SUBCASE("a network mount") { request.mount_table = mounted_as(t.dir, t.to, "nfs4"); }
    SUBCASE("a disk that cannot hold one") {
        request.trash_top = t.dir.path / "top";
        fs::create_directories(request.trash_top);
        chmod(request.trash_top.c_str(), 0500);
        if (geteuid() == 0) {
            return;  // root writes anywhere
        }
    }
    const TransferResult result = t.run(request);
    CHECK(result.errors.empty());
    CHECK(result.replaced == 1);
    CHECK(result.kept.empty());
    REQUIRE(t.asked.size() == 1);
    CHECK_FALSE(t.asked[0].kept);
    CHECK(read_file(t.to / "a.txt") == "new");
    CHECK_FALSE(fs::exists(t.trash));
}

TEST_CASE("replaced: asking makes no trash, replacing does") {
    Tree t;
    TransferRequest request = t.request(TransferKind::copy);
    request.trash_top = t.dir.path / "stick";
    fs::create_directories(request.trash_top);
    t.answer = Resolution::skip;
    CHECK(t.run(request).kept.empty());
    REQUIRE(t.asked.size() == 1);
    CHECK(t.asked[0].kept);
    CHECK(listing(request.trash_top).empty());
    CHECK_FALSE(fs::exists(t.trash));

    t.answer = Resolution::replace;
    const TransferResult result = t.run(request);
    REQUIRE(result.kept.size() == 1);
    const fs::path trash = request.trash_top / std::format(".Trash-{}", geteuid());
    CHECK(result.kept[0].trashed == trash / "files/a.txt");
}

TEST_CASE("replaced: links, second links and read-only files are kept as they are") {
    Tree t;
    make(t.from / "link", "new");
    fs::create_symlink("a.txt", t.to / "link");
    make(t.from / "read-only", "new");
    make(t.to / "read-only", "old read-only");
    fs::permissions(t.to / "read-only", fs::perms::owner_read);
    fs::create_hard_link(t.to / "a.txt", t.to / "second");

    const TransferResult copied =
        t.run(t.request(TransferKind::copy, {"a.txt", "link", "read-only"}));
    CHECK(copied.errors.empty());
    CHECK(copied.kept.size() == 3);
    CHECK(read_file(t.to / "second") == "old");
    CHECK(fs::is_symlink(t.trash / "files/link"));
    CHECK(read_file(t.trash / "files/read-only") == "old read-only");

    CHECK(t.swap(copied.kept).kept.size() == 3);
    CHECK(fs::is_symlink(t.to / "link"));
    CHECK(fs::hard_link_count(t.to / "a.txt") == 2);
    CHECK(fs::status(t.to / "read-only").permissions() == fs::perms::owner_read);
}

TEST_CASE("replaced: folders merged, by several threads, many files of one name") {
    constexpr int kFolders = 200;
    for (const TransferKind kind : {TransferKind::copy, TransferKind::move}) {
        Tree t;
        for (int i = 0; i < kFolders; ++i) {
            make(t.from / std::format("site/{}/index.html", i), std::format("new {}", i));
            make(t.to / std::format("site/{}/index.html", i), std::format("old {}", i));
        }
        make(t.from / "site/0/fresh.txt", "fresh");
        const TransferResult merged = t.run(t.request(kind, {"site"}));
        CHECK(merged.errors.empty());
        CHECK(merged.kept.size() == kFolders);
        CHECK(merged.items.size() == 1);
        CHECK(t.files().size() == kFolders);
        CHECK(fs::exists(t.trash / std::format("files/index.{}.html", kFolders)));

        if (kind == TransferKind::copy) {
            CHECK(t.swap(merged.kept).kept.size() == kFolders);
        } else {
            for (TransferRequest request :
                 nordend::views::move_back({.kind = FileOperation::Kind::move,
                                            .items = merged.items,
                                            .modes = {},
                                            .kept = merged.kept})) {
                request.trash = t.trash;
                CHECK(t.run(request).errors.empty());
            }
            CHECK(read_file(t.from / "site/7/index.html") == "new 7");
            CHECK(t.files().empty());
        }
        for (int i = 0; i < kFolders; ++i) {
            CHECK(read_file(t.to / std::format("site/{}/index.html", i)) ==
                  std::format("old {}", i));
        }
    }
}

TEST_CASE("replaced: by a link, and by a file restored from the trash") {
    Tree t;
    const TransferResult linked =
        nordend::fs::run_link(t.request(TransferKind::link), CancelToken{}, t.callbacks());
    CHECK(linked.errors.empty());
    CHECK(linked.replaced == 0);
    REQUIRE(linked.kept.size() == 1);
    CHECK(t.asked.back().kept);
    CHECK(fs::is_symlink(t.to / "a.txt"));
    const TransferResult unlinked = t.swap(linked.kept);
    CHECK(read_file(t.to / "a.txt") == "old");
    CHECK_FALSE(fs::is_symlink(t.to / "a.txt"));
    CHECK(fs::is_symlink(t.trash / "files/a.txt"));

    Tree r;
    CHECK(nordend::fs::run_trash({.kind = TransferKind::trash,
                                  .source = r.to,
                                  .names = {"a.txt"},
                                  .destination = r.trash},
                                 CancelToken{}, {})
              .errors.empty());
    make(r.to / "a.txt", "made since");
    std::ofstream{r.trash / "info/a.txt.trashinfo"}
        << "[Trash Info]\nPath=" << (r.to / "a.txt").string()
        << "\nDeletionDate=2026-01-02T03:04:05\n";
    const TransferResult restored =
        nordend::fs::run_restore({.kind = TransferKind::restore,
                                  .source = nordend::fs::trash_path(),
                                  .names = {(r.trash / "files/a.txt").string()},
                                  .destination = {},
                                  .trash = r.trash},
                                 CancelToken{}, r.callbacks());
    CHECK(restored.errors.empty());
    CHECK(restored.replaced == 0);
    REQUIRE(restored.kept.size() == 1);
    CHECK(read_file(r.to / "a.txt") == "old");
    CHECK(read_file(r.trash / "files/a.txt") == "made since");
    CHECK(r.infos() == Names{"a.txt.trashinfo"});
    CHECK(r.trashed().at(0).info.original == r.to / "a.txt");
    CHECK(r.trashed().at(0).info.deleted > "2026-12-01");  // now, not when the old one went
    CHECK(listing(r.trash) == Names{"files", "info"});
    CHECK(r.swap(restored.kept).errors.empty());
    CHECK(read_file(r.to / "a.txt") == "made since");
}

TEST_CASE("replaced: a file moved out of a folder below goes back into it") {
    Tree t;
    make(t.from / "2024/a.txt", "new below");
    const TransferResult moved = t.run(t.request(TransferKind::move, {"2024/a.txt"}));
    REQUIRE(moved.kept.size() == 1);
    CHECK(moved.kept[0].from == t.from / "2024/a.txt");
    CHECK(t.back(moved).errors.empty());
    CHECK(read_file(t.from / "2024/a.txt") == "new below");
    CHECK(read_file(t.from / "a.txt") == "new");
    CHECK(read_file(t.to / "a.txt") == "old");
}

TEST_CASE("replaced: the new file already gone, the old one comes back and stays") {
    SUBCASE("copied") {
        Tree t;
        const TransferResult copied = t.run(t.request(TransferKind::copy));
        fs::remove(t.to / "a.txt");
        const TransferResult undone = t.swap(copied.kept);
        CHECK(undone.errors.empty());
        CHECK(undone.brought_back == std::vector<fs::path>{t.to / "a.txt"});
        CHECK(read_file(t.to / "a.txt") == "old");
        CHECK(undone.kept.empty());  // nothing to swap it with again
    }
    SUBCASE("moved, with one of its sidecars") {
        for (const char* const gone : {"P.ORF", "P.ORF.xmp"}) {
            CAPTURE(gone);
            Tree t;
            for (const char* const name : {"P.ORF", "P.ORF.xmp"}) {
                make(t.from / name, std::string{"new "} + name);
                make(t.to / name, std::string{"old "} + name);
            }
            const TransferResult moved = t.run(t.request(TransferKind::move, {"P.ORF"}));
            REQUIRE(moved.kept.size() == 2);
            fs::remove(t.to / gone);
            const TransferResult undone = t.back(moved);
            CHECK(undone.errors.empty());
            CHECK(undone.brought_back.size() >= 1);
            CHECK(read_file(t.to / "P.ORF") == "old P.ORF");
            CHECK(read_file(t.to / "P.ORF.xmp") == "old P.ORF.xmp");
            CHECK(listing(t.from).size() == 2);  // a.txt and the one still there
            CHECK(t.files().empty());
            CHECK(t.infos().empty());
        }
    }
}

TEST_CASE("replaced: Keep both on an undo numbers the sidecars after their photo") {
    Tree t;
    for (const char* const name : {"P.ORF", "P.ORF.xmp"}) {
        make(t.from / name, std::string{"new "} + name);
        make(t.to / name, std::string{"old "} + name);
    }
    const TransferResult copied = t.run(t.request(TransferKind::copy, {"P.ORF"}));
    make(t.to / "P.ORF", "edited since");
    t.answer = Resolution::keep_both;
    const TransferResult undone = t.swap(copied.kept);
    CHECK(undone.errors.empty());
    CHECK(undone.items.empty());
    CHECK(undone.kept.empty());
    CHECK(undone.brought_back == std::vector<fs::path>{t.to / "P 2.ORF"});
    CHECK(read_file(t.to / "P 2.ORF") == "old P.ORF");
    CHECK(read_file(t.to / "P 2.ORF.xmp") == "old P.ORF.xmp");
    CHECK(read_file(t.to / "P.ORF") == "edited since");
    CHECK(read_file(t.to / "P.ORF.xmp") == "new P.ORF.xmp");
}

TEST_CASE("replaced: a stranger put in the trash while a move copies back is left there") {
    Tree t;
    TransferRequest request = t.request(TransferKind::move);
    request.force_copy = true;
    const TransferResult moved = t.run(request);
    TransferResult undone;
    {
        RenameProbe probe;
        bool once = false;
        probe.after = [&] {  // the copy has its name; the old file is not back yet
            if (!std::exchange(once, true)) {
                fs::remove(t.trash / "files/a.txt");
                make(t.trash / "files/a.txt", "a stranger");
            }
        };
        undone = t.back(moved, true);
    }
    CHECK(undone.gone == 1);
    CHECK(read_file(t.trash / "files/a.txt") == "a stranger");
    CHECK(t.infos() == Names{"a.txt.trashinfo"});
    CHECK(read_file(t.to / "a.txt") == "new");
    CHECK(read_file(t.from / "a.txt") == "new");
}

TEST_CASE("replaced: a folder that cannot go back to its name stays in the trash with its info") {
    Tree t;
    TransferResult result;
    {
        RenameProbe probe;
        int exchanges = 0;
        probe.before = [&](const std::string&, const std::string&, unsigned flags) {
            if (flags != RENAME_EXCHANGE) {
                return 0;
            }
            if (++exchanges == 2) {
                return EIO;
            }
            fs::remove(t.to / "a.txt");
            make(t.to / "a.txt/mine.txt", "mine");
            return 0;
        };
        result = t.run(t.request(TransferKind::move));
    }
    CHECK(result.errors.size() == 1);
    CHECK(read_file(t.trash / "files/a.txt/mine.txt") == "mine");
    CHECK(t.infos() == Names{"a.txt.trashinfo"});
    CHECK(read_file(t.to / "a.txt") == "new");
    CHECK(listing(t.from).empty());
}

TEST_CASE("replaced: a disk that is not there is an error, not a file lost") {
    Tree t;
    const TransferResult copied = t.run(t.request(TransferKind::copy));
    const fs::path away = t.dir.path / "away";
    fs::create_directories(away);
    fs::rename(t.to / "a.txt", away / "a.txt");
    fs::rename(t.trash, away / "Trash");
    const TransferResult undone = t.swap(copied.kept);
    CHECK(undone.gone == 0);
    CHECK(undone.errors.size() == 1);

    fs::rename(away / "a.txt", t.to / "a.txt");
    fs::rename(away / "Trash", t.trash);
    CHECK(t.swap(copied.kept).errors.empty());
    CHECK(read_file(t.to / "a.txt") == "old");
}

TEST_CASE("replaced: an undo needs no room for a new deletion date") {
    Tree t;
    const TransferResult copied = t.run(t.request(TransferKind::copy));
    fs::permissions(t.trash, fs::perms::owner_read | fs::perms::owner_exec);
    const TransferResult undone = t.swap(copied.kept);
    fs::permissions(t.trash, fs::perms::owner_all);
    CHECK(undone.errors.empty());
    CHECK(read_file(t.to / "a.txt") == "old");
}

TEST_CASE("replaced: a new deletion date leaves a path that looks like one alone") {
    Tree t;
    const std::string name = "DeletionDate=x.txt";
    make(t.from / name, "new");
    make(t.to / name, "old");
    const TransferResult copied = t.run(t.request(TransferKind::copy, {name}));
    REQUIRE(copied.kept.size() == 1);
    // As a program that does not encode '=' writes it.
    const fs::path info = t.trash / "info" / (name + ".trashinfo");
    const std::string path = "Path=" + (t.to / name).string() + "\n";
    std::ofstream{info} << "[Trash Info]\n" << path << "DeletionDate=2026-01-02T03:04:05\n";

    CHECK(t.swap(copied.kept).errors.empty());
    const std::string text = read_file(info);
    CHECK(text.starts_with("[Trash Info]\n" + path + "DeletionDate="));
    CHECK_FALSE(text.contains("2026-01-02"));
    const auto items = t.trashed();
    REQUIRE(items.size() == 1);
    CHECK(items[0].info.original == t.to / name);
}

TEST_CASE("replaced: files copied back by several threads each go to their own place") {
    Tree t;
    Names names;
    const auto text = [](const std::string& kind, int i) {
        return std::format("{} {} ", kind, i) + std::string(static_cast<std::size_t>(i) * 977, 'x');
    };
    for (int i = 0; i < 300; ++i) {
        names.push_back(std::format("{}.bin", i));
        make(t.from / names.back(), text("new", i));
        make(t.to / names.back(), text("old", i));
    }
    const TransferResult moved = t.run(t.request(TransferKind::move, names));
    REQUIRE(moved.kept.size() == 300);
    const TransferResult undone = t.back(moved, true);
    CHECK(undone.errors.empty());
    CHECK(undone.kept.size() == 300);
    for (int i = 0; i < 300; ++i) {
        const std::string& name = names[static_cast<std::size_t>(i)];
        CHECK(read_file(t.from / name) == text("new", i));
        CHECK(read_file(t.to / name) == text("old", i));
    }
    CHECK(t.back(undone, true).kept.size() == 300);
    for (int i = 0; i < 300; ++i) {
        const std::string& name = names[static_cast<std::size_t>(i)];
        CHECK_FALSE(fs::exists(t.from / name));
        CHECK(read_file(t.to / name) == text("new", i));
    }
}
