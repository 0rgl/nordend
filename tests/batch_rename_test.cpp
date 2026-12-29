#include "nordend/fs/batch_rename.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <stop_token>
#include <string>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

#include <doctest/doctest.h>

#include "nordend/core/file.hpp"
#include "temp_dir.hpp"

using nordend::fs::BatchRenamed;
using nordend::fs::NameChange;
using nordend::fs::NamePattern;
using nordend::fs::plan_one_name;
using nordend::fs::plan_renames;
using nordend::fs::rename_batch;
using nordend::fs::RenameItem;
using nordend::fs::RenamePlan;
using nordend::fs::RenameRules;
using nordend::test::TempDir;
namespace stdfs = std::filesystem;

namespace {

using Names = std::vector<std::string>;

std::string replaced(std::string_view pattern, NamePattern::Options options, std::string_view text,
                     std::string_view replacement) {
    const NamePattern compiled = NamePattern::compile(pattern, options);
    REQUIRE(compiled.error().empty());
    const NamePattern::Replaced result = compiled.replace(text, replacement);
    CHECK(result.problem.empty());
    return result.text;
}

std::vector<RenameItem> files(const Names& names) {
    std::vector<RenameItem> items;
    for (const std::string& name : names) {
        items.push_back({.name = name, .folder = false});
    }
    return items;
}

// from -> to of each planned item.
std::vector<std::pair<std::string, std::string>> renames(const RenamePlan& plan) {
    std::vector<std::pair<std::string, std::string>> pairs;
    pairs.reserve(plan.items.size());
    for (const nordend::fs::PlannedRename& item : plan.items) {
        pairs.emplace_back(item.from, item.to);
    }
    return pairs;
}

Names problems(const RenamePlan& plan) {
    Names found;
    for (const nordend::fs::PlannedRename& item : plan.items) {
        found.push_back(item.problem);
    }
    return found;
}

Names listing(const stdfs::path& directory) {
    Names names;
    for (const stdfs::directory_entry& entry : stdfs::directory_iterator{directory}) {
        names.push_back(entry.path().filename().string());
    }
    std::ranges::sort(names);
    return names;
}

// Files in directory, each holding its own name.
void make(const stdfs::path& directory, const Names& names) {
    for (const std::string& name : names) {
        std::ofstream{directory / name} << name;
    }
}

std::string contents(const stdfs::path& file) { return nordend::core::read_text_file(file).text; }

}  // namespace

TEST_CASE("NamePattern: plain text is taken as it is, in the pattern and the replacement") {
    CHECK(replaced("IMG", {}, "IMG_1 IMG_2", "trip") == "trip_1 trip_2");
    CHECK(replaced("a.b", {}, "axb a.b", "($1)") == "axb ($1)");
    CHECK(replaced("img", {.regex = false, .ignore_case = true}, "IMG_1", "x") == "x_1");
    CHECK(replaced("żółw", {.regex = false, .ignore_case = true}, "ŻÓŁW.jpg", "żaba") ==
          "żaba.jpg");
    CHECK(replaced("img", {}, "IMG_1", "x") == "IMG_1");
    CHECK(NamePattern::compile("", {}).replace("same", "x").text == "same");
}

TEST_CASE("NamePattern: a regular expression with groups") {
    const NamePattern::Options regex{.regex = true, .ignore_case = false};
    CHECK(replaced(R"(^Screenshot_(\d{8})_(\d{6})$)", regex, "Screenshot_20261115_143012",
                   "$2-$1") == "143012-20261115");
    CHECK(replaced(R"((?<day>\d+)\.(?<month>\d+))", regex, "on 15.11", "${month}/${day}") ==
          "on 11/15");
    CHECK(replaced(R"( \(\d+\)$)", regex, "report (1)", "") == "report");
    CHECK(replaced(" ", regex, "a b c", "_") == "a_b_c");
    CHECK(replaced("x", regex, "x", "$$5") == "$5");
    CHECK(replaced(R"(\w+)", regex, "zażółć", "[$0]") == "[zażółć]");      // Unicode's \w
    CHECK(replaced(R"((IMG)?_(\d+))", regex, "_0001", "$1$2") == "0001");  // unset: nothing
}

TEST_CASE("NamePattern: what cannot be used says why") {
    CHECK(NamePattern::compile("ż(", {.regex = true, .ignore_case = false})
              .error()
              .starts_with("The pattern is not valid at character 3: "));
    CHECK(NamePattern::compile("(", {}).error().empty());  // plain text
    CHECK(NamePattern::compile(std::string(NamePattern::kMaxLength + 1, 'a'), {}).error() ==
          "The pattern is too long (1000 bytes at most)");
    const NamePattern pattern = NamePattern::compile("(a)", {.regex = true, .ignore_case = false});
    CHECK_FALSE(pattern.replace("a", "$9").problem.empty());
}

TEST_CASE("NamePattern: a pattern that would backtrack for ages gives up on the name") {
    const NamePattern pattern =
        NamePattern::compile("(a+)+$", {.regex = true, .ignore_case = false});
    const auto start = std::chrono::steady_clock::now();
    const NamePattern::Replaced result = pattern.replace(std::string(250, 'a') + "!", "b");
    CHECK(result.problem == "The pattern takes too long on this name");
    CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds{1});
}

TEST_CASE("NamePattern: names that are not valid UTF-8 are searched too") {
    CHECK(replaced("caf", {}, "caf\xe9.txt", "bar") == "bar\xe9.txt");
    CHECK(replaced("t$", {.regex = true, .ignore_case = false}, "caf\xe9.txt", "T") ==
          "caf\xe9.txT");
}

TEST_CASE("plan_renames: numbers in the items' order, the extension kept") {
    const Names names{"Screenshot_20261115_143140.png", "Screenshot_20261115_143012.png", "notes"};
    RenameRules rules;
    rules.numbering = "bug-report_{n}";
    rules.padding = 2;
    const RenamePlan plan = plan_renames(files(names), rules, names);
    CHECK(plan.ready());
    CHECK(renames(plan) == std::vector<std::pair<std::string, std::string>>{
                               {"Screenshot_20261115_143140.png", "bug-report_01.png"},
                               {"Screenshot_20261115_143012.png", "bug-report_02.png"},
                               {"notes", "bug-report_03"}});

    rules.numbering = "{name} {n}";
    rules.padding = 0;
    rules.start = 10;
    rules.step = -5;
    CHECK(renames(plan_renames(files({"a.txt", "b.txt", "c.txt"}), rules, names)) ==
          std::vector<std::pair<std::string, std::string>>{
              {"a.txt", "a 10.txt"}, {"b.txt", "b 5.txt"}, {"c.txt", "c 0.txt"}});
}

TEST_CASE("plan_renames: the name, the extension or both; a folder's name is whole") {
    const std::vector<RenameItem> items{{.name = "photo.jpeg", .folder = false},
                                        {.name = "README", .folder = false},
                                        {.name = "trip.jpeg", .folder = true}};
    const Names entries{"photo.jpeg", "README", "trip.jpeg"};
    RenameRules rules;
    rules.find = "jpeg";
    rules.replace = "jpg";
    rules.part = RenameRules::Part::extension;
    CHECK(renames(plan_renames(items, rules, entries)) ==
          std::vector<std::pair<std::string, std::string>>{
              {"photo.jpeg", "photo.jpg"}, {"README", "README"}, {"trip.jpeg", "trip.jpeg"}});
    rules.part = RenameRules::Part::name;
    CHECK(renames(plan_renames(items, rules, entries)) ==
          std::vector<std::pair<std::string, std::string>>{
              {"photo.jpeg", "photo.jpeg"}, {"README", "README"}, {"trip.jpeg", "trip.jpg"}});
    rules.find = "o";
    rules.replace = "0";
    rules.part = RenameRules::Part::both;
    CHECK(plan_renames(items, rules, entries).items.front().to == "ph0t0.jpeg");
    rules.find = "jpeg";
    rules.replace = "";
    rules.part = RenameRules::Part::extension;
    CHECK(plan_renames(items, rules, entries).items.front().to == "photo");
}

TEST_CASE("plan_renames: conflicts are shown before anything moves") {
    const Names entries{"a.txt", "b.txt", "c.txt", "kept.txt"};
    RenameRules rules;
    rules.regex = true;

    rules.find = "^[ab]$";  // a and b would share a name
    rules.replace = "new";
    RenamePlan plan = plan_renames(files({"a.txt", "b.txt"}), rules, entries);
    CHECK_FALSE(plan.ready());
    CHECK(problems(plan) ==
          Names{"Another item would get this name", "Another item would get this name"});

    rules.replace = "c";
    plan = plan_renames(files({"a.txt"}), rules, entries);
    CHECK(problems(plan) == Names{"c.txt already exists"});

    rules.find = ".*";  // the whole name emptied
    rules.replace = "";
    rules.part = RenameRules::Part::both;
    plan = plan_renames(files({"a.txt"}), rules, entries);
    CHECK(problems(plan) == Names{"A name cannot be empty"});
    rules.replace = "x/y";
    CHECK(problems(plan_renames(files({"a.txt"}), rules, entries)) ==
          Names{"A name cannot contain /"});

    // Nothing changes: nothing to apply, and no problem.
    rules.find = "zzz";
    plan = plan_renames(files({"a.txt"}), rules, entries);
    CHECK_FALSE(plan.ready());
    CHECK(problems(plan) == Names{""});

    rules.find = "(";
    plan = plan_renames(files({"a.txt"}), rules, entries);
    CHECK_FALSE(plan.error.empty());
    CHECK(plan.items.empty());
    CHECK_FALSE(plan.ready());
}

TEST_CASE("plan_renames: swaps and chains are fine, an entry that stays is not") {
    // 1 -> 0 while 0 -> 1: each name is freed by the other.
    RenameRules swap;
    swap.numbering = "{n}";
    swap.start = 0;
    RenamePlan plan = plan_renames(files({"1", "0"}), swap, Names{"0", "1"});
    CHECK(plan.ready());
    CHECK(renames(plan) ==
          std::vector<std::pair<std::string, std::string>>{{"1", "0"}, {"0", "1"}});

    // 1 -> 2 while 2 -> 3: 2 is freed in time.
    RenameRules next;
    next.numbering = "{n}";
    next.start = 2;
    plan = plan_renames(files({"1", "2"}), next, Names{"1", "2"});  // 1 -> 2, 2 -> 3
    CHECK(plan.ready());

    // a -> b while b stays, or b is not renamed at all.
    RenameRules onto;
    onto.regex = true;
    onto.find = "^a$";
    onto.replace = "b";
    plan = plan_renames(files({"a", "b"}), onto, Names{"a", "b"});
    CHECK(problems(plan) == Names{"b already exists", ""});

    // 1 -> 2 while 2 -> 3, but 3 stays: 2 is not freed after all.
    plan = plan_renames(files({"1", "2"}), next, Names{"1", "2", "3"});
    CHECK(problems(plan) == Names{"2 already exists", "3 already exists"});
    plan = plan_renames(files({"a"}), onto, Names{"a", "b"});
    CHECK(problems(plan) == Names{"b already exists"});
}

TEST_CASE("plan_renames: numbering keeps the extension the replacement left") {
    const Names entries{"photo.jpg"};
    RenameRules rules;
    rules.find = "photo";
    rules.numbering = "img{n}";
    CHECK(plan_renames(files(entries), rules, entries).items.front().to == "img1.jpg");
    rules.find = "jpg";
    rules.replace = "tar.gz";
    rules.part = RenameRules::Part::extension;
    rules.numbering = "{name} {n}";
    CHECK(plan_renames(files(entries), rules, entries).items.front().to == "photo 1.tar.gz");

    // Only the extension left: the file would be hidden.
    rules.find = "IMG_0001";
    rules.replace = "";
    rules.part = RenameRules::Part::name;
    rules.numbering.clear();
    CHECK(problems(plan_renames(files({"IMG_0001.jpg"}), rules, Names{"IMG_0001.jpg"})) ==
          Names{"A name cannot be empty"});
}

TEST_CASE("plan_renames: darktable sidecars follow their photo, also when selected") {
    const Names entries{"P1.ORF", "P1.ORF.xmp", "P1_01.ORF.xmp", "P2.ORF", "Lake.ORF.xmp"};
    RenameRules rules;
    rules.find = "P";
    rules.replace = "Lake";
    rules.regex = false;
    const RenamePlan plan = plan_renames(files({"P1.ORF", "P1.ORF.xmp"}), rules, entries);
    REQUIRE(plan.items.size() == 1);  // the selected sidecar follows instead
    CHECK(plan.items.front().to == "Lake1.ORF");
    CHECK(plan.items.front().sidecars ==
          std::vector<std::pair<std::string, std::string>>{{"P1.ORF.xmp", "Lake1.ORF.xmp"},
                                                           {"P1_01.ORF.xmp", "Lake1_01.ORF.xmp"}});
    CHECK(plan.ready());

    // A sidecar's new name taken by another file: the photo cannot go.
    rules.find = "P2";
    rules.replace = "Lake";
    const Names with_sidecar{"P2.ORF", "P2.ORF.xmp", "Lake.ORF.xmp"};
    CHECK(problems(plan_renames(files({"P2.ORF"}), rules, with_sidecar)) ==
          Names{"Lake.ORF.xmp already exists"});

    // A photo that stays: its selected sidecar is renamed on its own.
    rules.find = "xmp";
    rules.replace = "XMP";
    rules.part = RenameRules::Part::extension;
    CHECK(renames(plan_renames(files({"P1.ORF", "P1.ORF.xmp"}), rules, entries)) ==
          std::vector<std::pair<std::string, std::string>>{{"P1.ORF", "P1.ORF"},
                                                           {"P1.ORF.xmp", "P1.ORF.XMP"}});

    // Multiple non-contiguous photos and selected sidecars, including search-result paths.
    const Names many{"a/P1.ORF",     "a/P1.ORF.xmp",  "a/other.txt",      "b/P3.ORF",
                     "b/P3.ORF.xmp", "b/.hidden.ORF", "b/.hidden.ORF.xmp"};
    RenameRules prefix;
    prefix.find = "P";
    prefix.replace = "Shot";
    prefix.regex = false;
    const RenamePlan multi = plan_renames(
        files({"b/P3.ORF", "a/P1.ORF.xmp", "b/.hidden.ORF", "a/P1.ORF", "b/P3.ORF.xmp"}), prefix,
        many);
    REQUIRE(multi.items.size() == 3);
    CHECK(renames(multi) ==
          std::vector<std::pair<std::string, std::string>>{{"b/P3.ORF", "b/Shot3.ORF"},
                                                           {"b/.hidden.ORF", "b/.hidden.ORF"},
                                                           {"a/P1.ORF", "a/Shot1.ORF"}});
    CHECK(multi.items[0].sidecars ==
          std::vector<std::pair<std::string, std::string>>{{"b/P3.ORF.xmp", "b/Shot3.ORF.xmp"}});
    CHECK(multi.items[2].sidecars ==
          std::vector<std::pair<std::string, std::string>>{{"a/P1.ORF.xmp", "a/Shot1.ORF.xmp"}});
}

TEST_CASE("plan_one_name: numbers only among items sharing an extension, case aside") {
    using Pairs = std::vector<std::pair<std::string, std::string>>;
    const Names entries{"a.jpg", "b.JPG", "c.png", "d", "notes.txt"};
    const std::vector<RenameItem> items{{.name = "a.jpg", .folder = false},
                                        {.name = "b.JPG", .folder = false},
                                        {.name = "c.png", .folder = false},
                                        {.name = "d", .folder = true}};
    const RenamePlan plan = plan_one_name(items, "Trip", entries);
    CHECK(renames(plan) == Pairs{{"a.jpg", "Trip 1.jpg"},
                                 {"b.JPG", "Trip 2.JPG"},
                                 {"c.png", "Trip.png"},
                                 {"d", "Trip"}});
    CHECK(plan.ready());

    // A folder and a file without an extension share one: both numbered.
    CHECK(
        renames(plan_one_name(
            std::vector<RenameItem>{{.name = "d", .folder = true}, {.name = "e", .folder = false}},
            "Trip", Names{"d", "e"})) == Pairs{{"d", "Trip 1"}, {"e", "Trip 2"}});
}

TEST_CASE("plan_one_name and plan_renames: .tar.gz and the like are one extension") {
    using Pairs = std::vector<std::pair<std::string, std::string>>;
    const Names entries{"a.tar.gz", "b.TAR.GZ", "c.gz", "d.tar"};
    CHECK(renames(plan_one_name(files({"a.tar.gz", "b.TAR.GZ", "c.gz", "d.tar"}), "Trip",
                                entries)) == Pairs{{"a.tar.gz", "Trip 1.tar.gz"},
                                                   {"b.TAR.GZ", "Trip 2.TAR.GZ"},
                                                   {"c.gz", "Trip.gz"},
                                                   {"d.tar", "Trip.tar"}});
    RenameRules rules;
    rules.find = "gz";
    rules.replace = "zst";
    rules.part = RenameRules::Part::extension;
    CHECK(renames(plan_renames(files({"a.tar.gz"}), rules, entries)) ==
          Pairs{{"a.tar.gz", "a.tar.zst"}});
    // Taken out of it, a part leaves no empty one behind.
    rules.replace = "";
    CHECK(renames(plan_renames(files({"a.tar.gz"}), rules, entries)) ==
          Pairs{{"a.tar.gz", "a.tar"}});
    rules.find = "tar";
    CHECK(renames(plan_renames(files({"a.tar.gz"}), rules, entries)) ==
          Pairs{{"a.tar.gz", "a.gz"}});
    rules = {};
    rules.numbering = "{name} {n}";
    CHECK(renames(plan_renames(files({"a.tar.gz", "c.gz"}), rules, entries)) ==
          Pairs{{"a.tar.gz", "a 1.tar.gz"}, {"c.gz", "c 2.gz"}});
}

TEST_CASE("plan_one_name: names taken by entries that stay are skipped, freed ones are not") {
    using Pairs = std::vector<std::pair<std::string, std::string>>;
    const Names entries{"a.jpg",    "b.jpg",      "c.jpg", "trip 2.jpg",
                        "Trip.png", "Trip 2.png", "x.png", "Trip 1.jpg"};
    // "Trip 1.jpg" is selected: its name is free for the first; "trip 2.jpg" stays, in another
    // case, so 2 is skipped.
    CHECK(renames(plan_one_name(files({"a.jpg", "Trip 1.jpg", "b.jpg", "x.png"}), "Trip",
                                entries)) == Pairs{{"a.jpg", "Trip 1.jpg"},
                                                   {"Trip 1.jpg", "Trip 3.jpg"},
                                                   {"b.jpg", "Trip 4.jpg"},
                                                   {"x.png", "Trip 3.png"}});
    // One that already has the name keeps it.
    const RenamePlan same = plan_one_name(files({"Trip.png", "c.jpg"}), "Trip", entries);
    CHECK(renames(same) == Pairs{{"Trip.png", "Trip.png"}, {"c.jpg", "Trip.jpg"}});
    CHECK(same.ready());
}

TEST_CASE("plan_one_name: sidecars follow their photo and count for its number") {
    const Names entries{"P1.ORF", "P1.ORF.xmp", "P2.ORF", "Trip 1.ORF.xmp", "notes.txt"};
    const RenamePlan plan =
        plan_one_name(files({"P1.ORF", "P1.ORF.xmp", "P2.ORF"}), "Trip", entries);
    REQUIRE(plan.items.size() == 2);  // the selected sidecar follows instead
    // "Trip 1.ORF" is free, but its sidecar's name is not.
    CHECK(plan.items[0].to == "Trip 2.ORF");
    CHECK(plan.items[0].sidecars ==
          std::vector<std::pair<std::string, std::string>>{{"P1.ORF.xmp", "Trip 2.ORF.xmp"}});
    CHECK(plan.items[1].to == "Trip 3.ORF");
    CHECK(plan.ready());
}

TEST_CASE(
    "plan_one_name: no name another item gets, or holds in another case, or a stray sidecar's") {
    using Pairs = std::vector<std::pair<std::string, std::string>>;
    // "TRIP 2.jpg" goes, but where case does not count it would stand in the way of "Trip 2.jpg"
    // until it did: skipped. Its own change of case is fine.
    CHECK(renames(plan_one_name(files({"TRIP 2.jpg", "a.jpg", "b.jpg"}), "Trip",
                                Names{"TRIP 2.jpg", "a.jpg", "b.jpg"})) ==
          Pairs{{"TRIP 2.jpg", "Trip 1.jpg"}, {"a.jpg", "Trip 3.jpg"}, {"b.jpg", "Trip 4.jpg"}});
    CHECK(
        renames(plan_one_name(files({"TRIP.jpg", "c.png"}), "Trip", Names{"TRIP.jpg", "c.png"})) ==
        Pairs{{"TRIP.jpg", "Trip.jpg"}, {"c.png", "Trip.png"}});

    // a takes "Trip" and its sidecar "Trip.xmp": c.XMP, alone with its extension, cannot.
    const RenamePlan sidecar =
        plan_one_name(files({"a", "c.XMP"}), "Trip", Names{"a", "a.xmp", "c.XMP"});
    CHECK(renames(sidecar) == Pairs{{"a", "Trip"}, {"c.XMP", "Trip 2.XMP"}});
    CHECK(sidecar.ready());

    // A sidecar left in the folder, its photo's or a duplicate's: a photo without sidecars of
    // its own would take it.
    CHECK(
        renames(plan_one_name(files({"P2.ORF", "P3.ORF"}), "Trip",
                              Names{"P2.ORF", "P3.ORF", "Trip 1.ORF.xmp", "Trip 3_01.ORF.xmp"})) ==
        Pairs{{"P2.ORF", "Trip 2.ORF"}, {"P3.ORF", "Trip 4.ORF"}});
}

TEST_CASE("plan_one_name: a duplicate sidecar never lands on another file's") {
    // "Trip_01.ORF.xmp" would be Trip_01.ORF's, which stays: Trip.ORF cannot take it along.
    const RenamePlan plan = plan_one_name(files({"P.ORF", "a.jpg"}), "Trip",
                                          Names{"P.ORF", "P_01.ORF.xmp", "Trip_01.ORF", "a.jpg"});
    REQUIRE(plan.items.size() == 2);
    CHECK(plan.items[0].to == "Trip 2.ORF");
    CHECK(plan.items[0].sidecars ==
          std::vector<std::pair<std::string, std::string>>{{"P_01.ORF.xmp", "Trip 2_01.ORF.xmp"}});
    CHECK(plan.ready());

    // An item's own other sidecar in another case is in the way too, until it goes.
    const RenamePlan own =
        plan_one_name(files({"P.ORF"}), "p_01", Names{"P.ORF", "P.ORF.xmp", "P_01.ORF.xmp"});
    REQUIRE(own.items.size() == 1);
    CHECK(own.items[0].to == "p_01 2.ORF");
}

TEST_CASE("plan_one_name: a file named like a sidecar never becomes another file's") {
    using Pairs = std::vector<std::pair<std::string, std::string>>;
    // e takes "Trip": c.xmp would be its sidecar as "Trip.xmp", in either order.
    CHECK(renames(plan_one_name(files({"e", "c.xmp"}), "Trip", Names{"e", "c.xmp"})) ==
          Pairs{{"e", "Trip"}, {"c.xmp", "Trip 2.xmp"}});
    CHECK(renames(plan_one_name(files({"c.xmp", "e"}), "Trip", Names{"c.xmp", "e"})) ==
          Pairs{{"c.xmp", "Trip.xmp"}, {"e", "Trip 2"}});
    // A file that stays: the same.
    CHECK(renames(plan_one_name(files({"c.xmp"}), "Trip", Names{"Trip", "c.xmp"})) ==
          Pairs{{"c.xmp", "Trip 2.xmp"}});
}

TEST_CASE("plan_one_name: whose sidecar is whose stays as it was") {
    using Pairs = std::vector<std::pair<std::string, std::string>>;
    // c.xmp as "P_01.ORF.xmp" would be a duplicate sidecar of P.ORF, which stays.
    CHECK(renames(plan_one_name(files({"c.xmp", "a.jpg"}), "P_01.ORF",
                                Names{"c.xmp", "a.jpg", "P.ORF"})) ==
          Pairs{{"c.xmp", "P_01.ORF 2.xmp"}, {"a.jpg", "P_01.ORF.jpg"}});
    // A folder named "IMG_01.CR2" would take IMG_01.CR2.xmp away from IMG.CR2.
    const std::vector<RenameItem> folder{{.name = "d", .folder = true}};
    CHECK(renames(plan_one_name(folder, "IMG_01.CR2", Names{"d", "IMG.CR2", "IMG_01.CR2.xmp"})) ==
          Pairs{{"d", "IMG_01.CR2 2"}});
    // A hidden file called ".xmp" has no extension: no sidecar rules.
    CHECK(renames(plan_one_name(files({".xmp", "e"}), "Trip", Names{".xmp", "e", "Tr"})) ==
          Pairs{{".xmp", "Trip 1"}, {"e", "Trip 2"}});
    // A folder that has the name keeps it, a sidecar of that name left there or not.
    const std::vector<RenameItem> trip{{.name = "Trip", .folder = true},
                                       {.name = "a.jpg", .folder = false}};
    CHECK(renames(plan_one_name(trip, "Trip", Names{"Trip", "Trip.xmp", "a.jpg"})) ==
          Pairs{{"Trip", "Trip"}, {"a.jpg", "Trip.jpg"}});
    // Trip keeps its name and its sidecar theirs: c.xmp does not take it.
    CHECK(renames(plan_one_name(files({"c.xmp", "Trip", "Trip.xmp"}), "Trip",
                                Names{"c.xmp", "Trip", "Trip.xmp"})) ==
          Pairs{{"c.xmp", "Trip 2.xmp"}, {"Trip", "Trip"}});
}

TEST_CASE("plan_one_name: non-ASCII case folds on case-insensitive file systems") {
    using Pairs = std::vector<std::pair<std::string, std::string>>;
    // An existing entry spelled in another Unicode case skips that number instead of failing later.
    CHECK(renames(plan_one_name(files({"a.jpg", "b.jpg"}), "Łódź",
                                Names{"a.jpg", "b.jpg", "łódź 1.jpg", "ŁÓDŹ 3.jpg"})) ==
          Pairs{{"a.jpg", "Łódź 2.jpg"}, {"b.jpg", "Łódź 4.jpg"}});

    // An item leaving in another Unicode case stays out of another item's way, while its own
    // change of case still works.
    CHECK(
        renames(plan_one_name(files({"ÄRGER 2.jpg", "a.jpg", "b.jpg"}), "Ärger",
                              Names{"ÄRGER 2.jpg", "a.jpg", "b.jpg"})) ==
        Pairs{{"ÄRGER 2.jpg", "Ärger 1.jpg"}, {"a.jpg", "Ärger 3.jpg"}, {"b.jpg", "Ärger 4.jpg"}});
    CHECK(
        renames(plan_one_name(files({"ŚWIT.jpg", "c.png"}), "Świt", Names{"ŚWIT.jpg", "c.png"})) ==
        Pairs{{"ŚWIT.jpg", "Świt.jpg"}, {"c.png", "Świt.png"}});

    // Non-ASCII extensions sharing a folded form number together; invalid UTF-8 still folds ASCII
    // and valid UTF-8 around it without failing.
    CHECK(renames(plan_one_name(files({"a.żółw", "b.ŻÓŁW"}), "Trip", Names{"a.żółw", "b.ŻÓŁW"})) ==
          Pairs{{"a.żółw", "Trip 1.żółw"}, {"b.ŻÓŁW", "Trip 2.ŻÓŁW"}});
    const std::string bad_existing = std::string{"\xFF"} + "łódź 1.jpg";
    const std::string bad_name = std::string{"\xFF"} + "Łódź";
    CHECK(renames(plan_one_name(files({"a.jpg", "b.jpg"}), bad_name,
                                Names{"a.jpg", "b.jpg", bad_existing})) ==
          Pairs{{"a.jpg", bad_name + " 2.jpg"}, {"b.jpg", bad_name + " 3.jpg"}});
    // Pure invalid UTF-8 bytes stay untouched without error.
    CHECK(renames(plan_one_name(files({"a.jpg", "b.jpg"}), "\xFF\xFE",
                                Names{"a.jpg", "b.jpg", "\xFF\xFE 1.jpg"})) ==
          Pairs{{"a.jpg", "\xFF\xFE 2.jpg"}, {"b.jpg", "\xFF\xFE 3.jpg"}});
}

TEST_CASE("plan_one_name: a kept sidecar-like file keeps its photo's name taken") {
    using Pairs = std::vector<std::pair<std::string, std::string>>;
    // Trip.xmp keeps its name: e, before it, cannot become its photo.
    CHECK(renames(plan_one_name(files({"e", "Trip.xmp"}), "Trip", Names{"e", "Trip.xmp"})) ==
          Pairs{{"e", "Trip 2"}, {"Trip.xmp", "Trip.xmp"}});
    // A name like a sidecar's has none: e, with its own, does not take "notes.xmp".
    CHECK(
        renames(plan_one_name(files({"e", "a.xmp"}), "notes.xmp", Names{"e", "e.xmp", "a.xmp"})) ==
        Pairs{{"e", "notes.xmp 2"}, {"a.xmp", "notes.xmp.xmp"}});
}

TEST_CASE("plan_one_name: a sidecar whose photo stays keeps its name") {
    using Pairs = std::vector<std::pair<std::string, std::string>>;
    CHECK(renames(plan_one_name(files({"P1.ORF.xmp", "a.jpg"}), "Trip",
                                Names{"P1.ORF", "P1.ORF.xmp", "a.jpg"})) ==
          Pairs{{"P1.ORF.xmp", "P1.ORF.xmp"}, {"a.jpg", "Trip.jpg"}});
    // It takes no number from the others sharing its extension.
    CHECK(renames(plan_one_name(files({"P1.ORF.xmp", "a.xmp", "b.xmp"}), "Trip",
                                Names{"P1.ORF", "P1.ORF.xmp", "a.xmp", "b.xmp"})) ==
          Pairs{{"P1.ORF.xmp", "P1.ORF.xmp"}, {"a.xmp", "Trip 1.xmp"}, {"b.xmp", "Trip 2.xmp"}});
}

TEST_CASE("plan_one_name: the one to keep keeps its name, the others take it from 2") {
    using Pairs = std::vector<std::pair<std::string, std::string>>;
    const Names entries{"IMG_1.jpg", "IMG_2.jpg", "IMG_3.JPG", "IMG_1 3.jpg", "a.png"};
    // A number an entry that stays has is skipped; one alone with its extension takes the name.
    CHECK(renames(plan_one_name(files({"IMG_1.jpg", "IMG_2.jpg", "IMG_3.JPG", "a.png"}), "IMG_1",
                                entries, "IMG_1.jpg")) == Pairs{{"IMG_1.jpg", "IMG_1.jpg"},
                                                                {"IMG_2.jpg", "IMG_1 2.jpg"},
                                                                {"IMG_3.JPG", "IMG_1 4.JPG"},
                                                                {"a.png", "IMG_1.png"}});
    // Its sidecars stay with it.
    const RenamePlan photos = plan_one_name(files({"P.ORF", "Q.ORF"}), "P",
                                            Names{"P.ORF", "P.ORF.xmp", "Q.ORF"}, "P.ORF");
    CHECK(renames(photos) == Pairs{{"P.ORF", "P.ORF"}, {"Q.ORF", "P 2.ORF"}});
    CHECK(photos.ready());
    // Wherever it is in the order: the others are numbered around it.
    CHECK(renames(plan_one_name(files({"IMG_2.jpg", "IMG_1.jpg"}), "IMG_1",
                                Names{"IMG_1.jpg", "IMG_2.jpg"}, "IMG_1.jpg")) ==
          Pairs{{"IMG_2.jpg", "IMG_1 2.jpg"}, {"IMG_1.jpg", "IMG_1.jpg"}});
    // Nothing else to change: nothing changes.
    CHECK_FALSE(plan_one_name(files({"IMG_1.jpg", "IMG_1.png"}), "IMG_1",
                              Names{"IMG_1.jpg", "IMG_1.png"}, "IMG_1.jpg")
                    .ready());
    // A sidecar that follows its photo, or a name that is not the item's: nothing changes.
    CHECK(renames(plan_one_name(files({"a.jpg.xmp", "a.jpg"}), "a.jpg", Names{"a.jpg", "a.jpg.xmp"},
                                "a.jpg.xmp")) == Pairs{{"a.jpg", "a.jpg"}});
    CHECK_FALSE(plan_one_name(files({"IMG_1.jpg", "IMG_2.jpg"}), "IMG_1",
                              Names{"IMG_1.jpg", "IMG_2.jpg"}, "IMG_2.jpg")
                    .ready());
}

TEST_CASE("plan_one_name: a name that cannot be one is a problem for every item") {
    const Names entries{"a.jpg", "b.png"};
    CHECK(problems(plan_one_name(files({"a.jpg", "b.png"}), "", entries)) ==
          Names{"A name cannot be empty", "A name cannot be empty"});
    CHECK(problems(plan_one_name(files({"a.jpg", "b.png"}), "x/y", entries)) ==
          Names{"A name cannot contain /", "A name cannot contain /"});
    CHECK_FALSE(plan_one_name(files({"a.jpg", "b.png"}), std::string(260, 'x'), entries).ready());
    CHECK(plan_one_name(files({}), "Trip", entries).items.empty());
}

TEST_CASE("rename_batch: swaps and chains, in any order") {
    const TempDir dir;
    make(dir.path, {"a", "b", "1", "2"});
    const std::vector<NameChange> changes{{.from = "a", .to = "b"},
                                          {.from = "b", .to = "a"},
                                          {.from = "1", .to = "2"},
                                          {.from = "2", .to = "3"}};
    const BatchRenamed result = rename_batch(dir.path, changes);
    CHECK(result.problem.empty());
    CHECK(result.renamed == changes);
    CHECK(listing(dir.path) == Names{"2", "3", "a", "b"});
    CHECK(contents(dir.path / "a") == "b");
    CHECK(contents(dir.path / "b") == "a");
    CHECK(contents(dir.path / "3") == "2");
    CHECK(contents(dir.path / "2") == "1");
}

TEST_CASE("rename_batch: darktable sidecars follow a file, not a folder") {
    const TempDir dir;
    make(dir.path, {"P1.ORF", "P1.ORF.xmp", "P1_01.ORF.xmp", "P2.ORF"});
    stdfs::create_directory(dir.path / "Trip");
    make(dir.path, {"Trip.xmp"});
    const BatchRenamed result =
        rename_batch(dir.path, std::vector<NameChange>{{.from = "P1.ORF", .to = "Lake.ORF"},
                                                       {.from = "Trip", .to = "Lake"},
                                                       {.from = "P2.ORF", .to = "P2.ORF"}});
    CHECK(result.problem.empty());
    CHECK(result.sidecars == 2);
    CHECK(result.renamed.size() == 2);  // the one that stays is no change
    CHECK(listing(dir.path) ==
          Names{"Lake", "Lake.ORF", "Lake.ORF.xmp", "Lake_01.ORF.xmp", "P2.ORF", "Trip.xmp"});
}

TEST_CASE("rename_batch: a step that fails puts everything back") {
    const TempDir dir;
    make(dir.path, {"x", "a", "c", "P.ORF", "P.ORF.xmp"});
    // x and P (with its sidecar) get their new names first; c is taken since the plan.
    BatchRenamed result =
        rename_batch(dir.path, std::vector<NameChange>{{.from = "x", .to = "y"},
                                                       {.from = "P.ORF", .to = "Q.ORF"},
                                                       {.from = "a", .to = "c"}});
    CHECK(result.problem == "c already exists");
    CHECK(result.renamed.empty());
    CHECK(result.sidecars == 0);
    CHECK(result.stranded.empty());
    CHECK(listing(dir.path) == Names{"P.ORF", "P.ORF.xmp", "a", "c", "x"});
    CHECK(contents(dir.path / "x") == "x");
    CHECK(contents(dir.path / "c") == "c");

    // Gone since the plan: nothing moves either.
    result = rename_batch(
        dir.path, std::vector<NameChange>{{.from = "x", .to = "y"}, {.from = "gone", .to = "z"}});
    CHECK(result.problem.starts_with("Cannot rename gone: "));
    CHECK(listing(dir.path) == Names{"P.ORF", "P.ORF.xmp", "a", "c", "x"});
}

TEST_CASE("rename_batch: only names of the folder's own entries") {
    const TempDir dir;
    stdfs::create_directory(dir.path / "inner");
    make(dir.path / "inner", {"a"});
    make(dir.path, {"b"});
    for (const NameChange& change :
         {NameChange{.from = "b", .to = "../b"}, NameChange{.from = "inner/a", .to = "a"},
          NameChange{.from = "b", .to = ".."}, NameChange{.from = "b", .to = ""}}) {
        const BatchRenamed result =
            rename_batch(dir.path / "inner", std::vector<NameChange>{change});
        CHECK_FALSE(result.problem.empty());
        CHECK(result.renamed.empty());
    }
    CHECK(rename_batch(dir.path,
                       std::vector<NameChange>{{.from = "b", .to = "c"}, {.from = "b", .to = "d"}})
              .renamed.empty());
    CHECK(listing(dir.path) == Names{"b", "inner"});
    CHECK(listing(dir.path / "inner") == Names{"a"});
}

TEST_CASE("rename_batch: a long chain goes from its end") {
    const TempDir dir;
    std::vector<NameChange> changes;
    for (int i = 1; i <= 200; ++i) {
        make(dir.path, {std::to_string(i)});
        changes.push_back({.from = std::to_string(i), .to = std::to_string(i + 1)});
    }
    const BatchRenamed result = rename_batch(dir.path, changes);
    CHECK(result.problem.empty());
    CHECK(result.renamed.size() == 200);
    CHECK_FALSE(stdfs::exists(dir.path / "1"));
    CHECK(contents(dir.path / "2") == "1");
    CHECK(contents(dir.path / "201") == "200");
    CHECK(listing(dir.path).size() == 200);
}

TEST_CASE("rename_batch: a folder whose names cannot be read moves nothing") {
    if (geteuid() == 0) {
        return;  // root reads it all the same
    }
    const TempDir dir;
    const stdfs::path locked = dir.path / "locked";
    stdfs::create_directory(locked);
    make(locked, {"P.ORF", "P.ORF.xmp"});
    stdfs::permissions(locked, stdfs::perms::owner_write | stdfs::perms::owner_exec);
    const BatchRenamed result =
        rename_batch(locked, std::vector<NameChange>{{.from = "P.ORF", .to = "Q.ORF"}});
    stdfs::permissions(locked, stdfs::perms::owner_all);
    CHECK(result.problem.starts_with("Cannot rename in locked: "));
    CHECK(listing(locked) == Names{"P.ORF", "P.ORF.xmp"});
}

TEST_CASE("rename_batch: two changes wanting one name move nothing") {
    const TempDir dir;
    make(dir.path, {"a", "b"});
    const BatchRenamed result = rename_batch(
        dir.path, std::vector<NameChange>{{.from = "a", .to = "c"}, {.from = "b", .to = "c"}});
    CHECK(result.problem == "c already exists");
    CHECK(listing(dir.path) == Names{"a", "b"});
}

TEST_CASE("rename_batch: a change of case alone, also where case does not count") {
    // Where case does not count (FAT, exFAT, casefold), "b.jpg" finds "b.JPG" itself: the change
    // goes through a hidden name.
    const TempDir dir;
    make(dir.path, {"b.JPG", "x"});
    BatchRenamed result = rename_batch(
        dir.path,
        std::vector<NameChange>{{.from = "x", .to = "y"}, {.from = "b.JPG", .to = "b.jpg"}});
    CHECK(result.problem.empty());
    CHECK(listing(dir.path) == Names{"b.jpg", "y"});

    // Where case counts, two hard links are two entries: the name is taken, nothing moves.
    std::error_code linked;
    stdfs::create_hard_link(dir.path / "b.jpg", dir.path / "b.JPG", linked);
    if (!linked) {
        result = rename_batch(dir.path, std::vector<NameChange>{{.from = "y", .to = "z"},
                                                                {.from = "b.jpg", .to = "b.JPG"}});
        CHECK(result.problem == "b.JPG already exists");
        CHECK(result.stranded.empty());
        CHECK(listing(dir.path) == Names{"b.JPG", "b.jpg", "y"});
    }
}

TEST_CASE("plan_renames and plan_one_name: only regular files take darktable sidecars") {
    using Pairs = std::vector<std::pair<std::string, std::string>>;
    const Names entries{"link.ORF", "link.ORF.xmp", "other.ORF"};
    const std::vector<RenameItem> link_and_xmp{
        {.name = "link.ORF", .folder = false, .regular = false},
        {.name = "link.ORF.xmp", .folder = false, .regular = true}};

    // Batch rename: a symlink's .xmp does not follow it, and stays its own item when selected.
    RenameRules rules;
    rules.find = "link";
    rules.replace = "trip";
    const RenamePlan batch = plan_renames(link_and_xmp, rules, entries);
    CHECK(renames(batch) == Pairs{{"link.ORF", "trip.ORF"}, {"link.ORF.xmp", "trip.ORF.xmp"}});
    CHECK(batch.items[0].sidecars.empty());
    CHECK(batch.ready());

    // When only the symlink is selected, its .xmp is not listed as a sidecar either.
    const RenamePlan link_only = plan_renames(std::span{link_and_xmp}.first(1), rules, entries);
    REQUIRE(link_only.items.size() == 1);
    CHECK(link_only.items[0].to == "trip.ORF");
    CHECK(link_only.items[0].sidecars.empty());

    // One name: both rename on their own; keep on the .xmp is not treated as a follower.
    const RenamePlan one = plan_one_name(link_and_xmp, "Trip", entries);
    CHECK(renames(one) == Pairs{{"link.ORF", "Trip.ORF"}, {"link.ORF.xmp", "Trip.xmp"}});
    CHECK(one.items[0].sidecars.empty());
    CHECK(one.ready());

    const RenamePlan kept = plan_one_name(
        std::vector<RenameItem>{{.name = "link.ORF", .folder = false, .regular = false},
                                {.name = "link.ORF.xmp", .folder = false, .regular = true},
                                {.name = "other.xmp", .folder = false, .regular = true}},
        "link.ORF", Names{"link.ORF", "link.ORF.xmp", "other.xmp"}, "link.ORF.xmp");
    CHECK(renames(kept) == Pairs{{"link.ORF", "link.ORF.ORF"},
                                 {"link.ORF.xmp", "link.ORF.xmp"},
                                 {"other.xmp", "link.ORF 2.xmp"}});
    CHECK(kept.ready());

    // On disk, rename_batch() leaves the symlink's .xmp alone, matching the plan.
    const TempDir dir;
    make(dir.path, {"target.ORF", "link.ORF.xmp"});
    stdfs::create_symlink(dir.path / "target.ORF", dir.path / "link.ORF");
    const BatchRenamed applied =
        rename_batch(dir.path, std::vector<NameChange>{{.from = "link.ORF", .to = "trip.ORF"}});
    CHECK(applied.problem.empty());
    CHECK(applied.sidecars == 0);
    CHECK(listing(dir.path) == Names{"link.ORF.xmp", "target.ORF", "trip.ORF"});
}

TEST_CASE("plan_renames: paths of several folders, each name checked in its own") {
    const Names entries{"a/x.jpg", "a/y.jpg", "a_12.b/x.jpg", "a_12.b/x.xmp", "a.b/x", "c/x.jpg"};
    const std::vector<RenameItem> items = files({"a/x.jpg", "a_12.b/x.jpg", "c/x.jpg", "a.b/x"});
    RenameRules rules;
    rules.find = "x";
    rules.replace = "y";
    const RenamePlan plan = plan_renames(items, rules, entries);
    CHECK(renames(plan) ==
          std::vector<std::pair<std::string, std::string>>{{"a/x.jpg", "a/y.jpg"},
                                                           {"a_12.b/x.jpg", "a_12.b/y.jpg"},
                                                           {"c/x.jpg", "c/y.jpg"},
                                                           {"a.b/x", "a.b/y"}});
    CHECK(problems(plan) == Names{"y.jpg already exists", "", "", ""});
    CHECK(plan.items.back().sidecars.empty());

    // A slash typed never leads to another folder.
    rules.replace = "../c/q";
    const RenamePlan slash = plan_renames(files({"a/x.jpg"}), rules, entries);
    REQUIRE(slash.items.size() == 1);
    CHECK_FALSE(slash.ready());

    // Numbers go on from folder to folder.
    const RenamePlan one = plan_one_name(files({"a/x.jpg", "c/x.jpg"}), "y", entries);
    CHECK(renames(one) == std::vector<std::pair<std::string, std::string>>{
                              {"a/x.jpg", "a/y 1.jpg"}, {"c/x.jpg", "c/y 2.jpg"}});
}

TEST_CASE("rename_paths: putting back leaves a sidecar that was there before") {
    const TempDir dir;
    stdfs::create_directories(dir.path / "a");
    stdfs::create_directories(dir.path / "b");
    make(dir.path / "a", {"a.jpg", "b.jpg.xmp", "c.jpg", "c.jpg.xmp"});
    make(dir.path / "b", {"x", "y"});
    const auto change = [&dir](const char* folder, const char* from, const char* to) {
        return nordend::fs::PlacedItem{.from = dir.path / folder / from,
                                       .to = dir.path / folder / to};
    };
    const nordend::fs::PathsRenamed result = nordend::fs::rename_paths(
        dir.path, std::vector{change("a", "a.jpg", "b.jpg"), change("a", "c.jpg", "d.jpg"),
                              change("b", "x", "y")});
    CHECK_FALSE(result.problem.empty());
    CHECK(result.renamed.empty());
    CHECK(result.stranded.empty());
    CHECK(listing(dir.path / "a") == Names{"a.jpg", "b.jpg.xmp", "c.jpg", "c.jpg.xmp"});
}

TEST_CASE("rename_paths: a name that cannot be given back keeps only its own file renamed") {
    const TempDir dir;
    stdfs::create_directories(dir.path / "a");
    stdfs::create_directories(dir.path / "b");
    make(dir.path / "a", {"p", "q", "q2"});
    make(dir.path / "b", {"x", "taken"});
    std::vector<nordend::fs::PlacedItem> changes{
        {.from = dir.path / "a" / "p", .to = dir.path / "a" / "p new"},
        {.from = dir.path / "a" / "q", .to = dir.path / "a" / "q new"},
        {.from = dir.path / "a" / "q2", .to = dir.path / "a" / "q"},
        {.from = dir.path / "b" / "x", .to = dir.path / "b" / "taken"}};
    // The first change goes last, so the one that fails comes after all these.
    for (int i = 0; i < 3'000; ++i) {
        make(dir.path / "b", {std::to_string(i)});
        changes.push_back({.from = dir.path / "b" / std::to_string(i),
                           .to = dir.path / "b" / std::format("{} new", i)});
    }
    // Another program makes the old name again as soon as it is free.
    std::jthread other{[&dir](const std::stop_token& stop) {
        while (!stop.stop_requested()) {
            if (stdfs::exists(dir.path / "a" / "p new")) {
                make(dir.path / "a", {"p"});
                return;
            }
        }
    }};
    const nordend::fs::PathsRenamed result = nordend::fs::rename_paths(dir.path, changes);
    other.request_stop();
    CHECK_FALSE(result.problem.empty());
    REQUIRE(result.renamed.size() == 1);
    CHECK(result.renamed.front().from == dir.path / "a" / "p");
    CHECK(result.renamed.front().to == dir.path / "a" / "p new");
    CHECK(result.stranded.size() == 1);
    CHECK(listing(dir.path / "a") == Names{"p", "p new", "q", "q2"});
    CHECK(listing(dir.path / "b").size() == 3'002);
}

TEST_CASE("rename_batch: case-differing chain and cycle succeed and undo cleanly") {
    const TempDir dir;
    make(dir.path, {"B.txt", "a.txt"});
    const std::vector<NameChange> forward{{.from = "B.txt", .to = "c.txt"},
                                          {.from = "a.txt", .to = "b.txt"}};
    const BatchRenamed done = rename_batch(dir.path, forward);
    CHECK(done.problem.empty());
    CHECK(listing(dir.path) == Names{"b.txt", "c.txt"});
    CHECK(contents(dir.path / "b.txt") == "a.txt");
    CHECK(contents(dir.path / "c.txt") == "B.txt");

    // Reversing the chain returns the exact original names and contents.
    const std::vector<NameChange> backward{{.from = "c.txt", .to = "B.txt"},
                                           {.from = "b.txt", .to = "a.txt"}};
    const BatchRenamed undone = rename_batch(dir.path, backward);
    CHECK(undone.problem.empty());
    CHECK(listing(dir.path) == Names{"B.txt", "a.txt"});
    CHECK(contents(dir.path / "a.txt") == "a.txt");
    CHECK(contents(dir.path / "B.txt") == "B.txt");

    // Case-differing cycle.
    const TempDir cycle_dir;
    make(cycle_dir.path, {"A.txt", "B.txt"});
    const BatchRenamed cycled =
        rename_batch(cycle_dir.path, std::vector<NameChange>{{.from = "A.txt", .to = "b.txt"},
                                                             {.from = "B.txt", .to = "a.txt"}});
    CHECK(cycled.problem.empty());
    CHECK(listing(cycle_dir.path) == Names{"a.txt", "b.txt"});
    CHECK(contents(cycle_dir.path / "a.txt") == "B.txt");
    CHECK(contents(cycle_dir.path / "b.txt") == "A.txt");

    // On a case-sensitive disk, a real hard link at b.txt (outside changes) is never overwritten.
    const TempDir link_dir;
    make(link_dir.path, {"B.txt", "a.txt"});
    std::error_code linked;
    stdfs::create_hard_link(link_dir.path / "B.txt", link_dir.path / "b.txt", linked);
    if (!linked) {
        const BatchRenamed refused = rename_batch(link_dir.path, forward);
        CHECK(refused.problem == "b.txt already exists");
        CHECK(listing(link_dir.path) == Names{"B.txt", "a.txt", "b.txt"});
        CHECK(contents(link_dir.path / "b.txt") == "B.txt");
    }
}
