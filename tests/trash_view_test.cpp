#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>
#include <xkbcommon/xkbcommon-keysyms.h>

#include <doctest/doctest.h>

#include "nordend/core/event_loop.hpp"
#include "nordend/core/worker_pool.hpp"
#include "nordend/fs/directory_model.hpp"
#include "nordend/fs/directory_watcher.hpp"
#include "nordend/fs/erase.hpp"
#include "nordend/fs/mime.hpp"
#include "nordend/fs/places.hpp"
#include "nordend/fs/trash.hpp"
#include "nordend/views/browser.hpp"
#include "temp_dir.hpp"

using nordend::core::CancelToken;
using nordend::core::EventLoop;
using nordend::fs::Conflict;
using nordend::fs::Resolution;
using nordend::fs::TransferKind;
using nordend::fs::TransferRequest;
using nordend::fs::TransferResult;
using nordend::fs::TrashSources;
using nordend::test::TempDir;
using nordend::views::Browser;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

namespace {

using Names = std::vector<std::string>;

Names listing(const fs::path& directory) {
    Names names;
    for (const fs::directory_entry& entry : fs::directory_iterator{directory}) {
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

// A home with a trash, and a "disk" (a top directory) with its own; the trash folder reads these
// while the fixture lives.
struct Trashes {
    TempDir dir;
    fs::path home = dir.path / "home";
    fs::path photos = home / "photos";
    fs::path disk = dir.path / "disk";
    TrashSources before = nordend::fs::trash_sources();
    TrashSources sources{
        .home = home / ".local/share/Trash", .tops = std::vector<fs::path>{disk}, .uid = geteuid()};

    Trashes() {
        fs::create_directories(photos);
        fs::create_directories(disk / "shots");
        nordend::fs::set_trash_sources(sources);
    }

    ~Trashes() { nordend::fs::set_trash_sources(before); }

    Trashes(const Trashes&) = delete;
    Trashes& operator=(const Trashes&) = delete;
    Trashes(Trashes&&) = delete;
    Trashes& operator=(Trashes&&) = delete;

    static void make(const fs::path& file, std::string_view text) {
        fs::create_directories(file.parent_path());
        std::ofstream{file} << text;
    }

    // Trashes directory's names as Delete does; the disk's go to its own trash.
    void trash(const fs::path& directory, const Names& names) const {
        TransferRequest request{
            .kind = TransferKind::trash,
            .source = directory,
            .names = names,
            .destination = sources.home,
            .force_copy = false,
            .trash_top = directory.string().starts_with(disk.string()) ? disk : fs::path{}};
        const TransferResult result = nordend::fs::run_trash(request, CancelToken{}, {});
        REQUIRE(result.errors.empty());
        REQUIRE(result.refused.empty());
    }

    [[nodiscard]] fs::path disk_trash() const { return disk / std::format(".Trash-{}", geteuid()); }
};

TransferResult restore(const Names& paths, Resolution answer = Resolution::skip,
                       std::vector<Conflict>* asked = nullptr) {
    nordend::fs::TransferCallbacks callbacks;
    callbacks.resolve = [answer, asked](const Conflict& conflict) {
        if (asked != nullptr) {
            asked->push_back(conflict);
        }
        return answer;
    };
    return nordend::fs::run_restore({.kind = TransferKind::restore,
                                     .source = nordend::fs::trash_path(),
                                     .names = paths,
                                     .destination = {},
                                     .force_copy = false},
                                    CancelToken{}, callbacks);
}

}  // namespace

TEST_CASE("trash folder: .trashinfo files as the specification has them") {
    using nordend::fs::parse_trash_info;
    const auto info = parse_trash_info(
        "[Trash Info]\nPath=/home/me/a%20b%C3%A8.txt\nDeletionDate=2026-10-29T21:25:31\n"
        "Path=/ignored\n",
        "/top");
    REQUIRE(info.has_value());
    CHECK(info.value_or(nordend::fs::TrashInfo{}).original == "/home/me/a bè.txt");
    CHECK(info.value_or(nordend::fs::TrashInfo{}).deleted == "2026-10-29T21:25:31");
    // Relative to the top directory; other groups and comments ignored.
    const auto relative = parse_trash_info(
        "# a comment\n[Trash Info]\r\nPath=shots/P1.ORF\r\n[Other]\nPath=/no\n", "/media/disk");
    CHECK(relative.value_or(nordend::fs::TrashInfo{}).original == "/media/disk/shots/P1.ORF");
    CHECK_FALSE(parse_trash_info("[Desktop Entry]\nPath=/x\n", "/").has_value());
    CHECK_FALSE(parse_trash_info("[Trash Info]\nDeletionDate=2026-10-29T21:25:31\n", "/"));
}

TEST_CASE("trash folder: every trash merged, by original name, the newer ones numbered") {
    Trashes t;
    Trashes::make(t.photos / "a.txt", "first");
    t.trash(t.photos, {"a.txt"});
    Trashes::make(t.disk / "shots" / "a.txt", "second, on the disk");
    t.trash(t.disk / "shots", {"a.txt"});
    Trashes::make(t.photos / "P1.ORF", "raw");
    Trashes::make(t.photos / "P1.ORF.xmp", "xmp");
    t.trash(t.photos, {"P1.ORF"});
    // Not items: a file without its .trashinfo, a .trashinfo without its file.
    Trashes::make(t.sources.home / "files" / "orphan", "x");
    Trashes::make(t.sources.home / "info" / "ghost.trashinfo", "[Trash Info]\nPath=/ghost\n");

    const std::vector<nordend::fs::TrashDir> trashes = nordend::fs::existing_trashes(t.sources);
    REQUIRE(trashes.size() == 2);
    CHECK(trashes[0].path == t.sources.home);
    CHECK(trashes[1].path == t.disk_trash());

    std::vector<nordend::fs::TrashedItem> items = nordend::fs::list_trash(t.sources);
    std::ranges::sort(items, {}, &nordend::fs::TrashedItem::name);
    Names names;
    for (const auto& item : items) {
        names.push_back(item.name);
    }
    REQUIRE(names.size() == 4);
    // Trashed in the same second: either a.txt may be the older; both are listed, one numbered.
    CHECK(names == Names{"P1.ORF", "P1.ORF.xmp", "a.2.txt", "a.txt"});
    const auto plain =
        std::ranges::find(items, std::string{"a.txt"}, &nordend::fs::TrashedItem::name);
    CHECK((plain->info.original == t.photos / "a.txt" ||
           plain->info.original == t.disk / "shots" / "a.txt"));
}

TEST_CASE("trash folder: restoring puts items back, folders made again, sidecars along") {
    Trashes t;
    Trashes::make(t.photos / "P1.ORF", "raw");
    Trashes::make(t.photos / "P1.ORF.xmp", "xmp");
    Trashes::make(t.photos / "P1_01.ORF.xmp", "copy");
    Trashes::make(t.photos / "Trip" / "x.txt", "x");
    t.trash(t.photos, {"P1.ORF", "Trip"});
    fs::remove_all(t.photos);  // the folder they came from is gone

    const fs::path files = t.sources.home / "files";
    const TransferResult result = restore({(files / "P1.ORF").string(), (files / "Trip").string()});
    CHECK(result.errors.empty());
    CHECK(result.placed == Names{"P1.ORF", "Trip"});
    CHECK(result.files_done == 4);  // with its two sidecars
    CHECK(listing(t.photos) == Names{"P1.ORF", "P1.ORF.xmp", "P1_01.ORF.xmp", "Trip"});
    CHECK(read_file(t.photos / "Trip" / "x.txt") == "x");
    CHECK(listing(files).empty());
    CHECK(listing(t.sources.home / "info").empty());

    // Not there any more.
    const TransferResult gone = restore({(files / "P1.ORF").string()});
    CHECK(gone.errors == Names{"P1.ORF: not in the trash any more"});
}

TEST_CASE("trash folder: a relative path that leads off its disk is marked") {
    using nordend::fs::parse_trash_info;
    const auto outside = [](const char* path, const char* top) {
        const std::string text = std::string{"[Trash Info]\nPath="} + path + "\n";
        return parse_trash_info(text, top).value_or(nordend::fs::TrashInfo{}).outside;
    };
    CHECK(outside("../../home/me/x.txt", "/media/disk"));
    CHECK(outside("shots/../../x.txt", "/media/disk"));
    CHECK(outside(".", "/media/disk"));  // the disk's top itself
    CHECK_FALSE(outside("shots/../x.txt", "/media/disk"));
    CHECK_FALSE(outside("shots/x.txt", "/media/disk/"));
    // An absolute path is left to Restore, on the disk itself: a mount has more than one name.
    CHECK_FALSE(outside("/home/me/x.txt", "/media/disk"));
}

TEST_CASE("trash folder: a disk's entry that points off the disk is listed, never restored") {
    Trashes t;
    const fs::path mine = t.disk_trash();
    const auto put = [&](const std::string& name, const std::string& path) {
        Trashes::make(mine / "files" / name, name);
        Trashes::make(mine / "info" / (name + ".trashinfo"),
                      "[Trash Info]\nPath=" + path + "\nDeletionDate=2026-11-23T23:40:00\n");
    };
    put("escaped.txt", "../victim/made/escaped.txt");
    put("inside.txt", (t.disk / "shots" / "inside.txt").string());  // absolute, on the disk
    put("relative.txt", "shots/relative.txt");
    Trashes::make(t.disk / "plain", "a file, not a folder");
    put("under-file.txt", "plain/sub/under-file.txt");

    std::vector<nordend::fs::TrashedItem> items = nordend::fs::list_trash(t.sources);
    std::ranges::sort(items, {}, &nordend::fs::TrashedItem::name);
    REQUIRE(items.size() == 4);
    CHECK(items[0].name == "escaped.txt");
    CHECK(items[0].info.outside);
    CHECK_FALSE(items[1].info.outside);
    CHECK_FALSE(items[2].info.outside);
    CHECK_FALSE(items[3].info.outside);

    const TransferResult refused = restore({(mine / "files" / "escaped.txt").string()});
    CHECK(refused.files_done == 0);
    CHECK(refused.errors ==
          Names{"escaped.txt: its trash entry points outside its disk: not restored"});
    CHECK_FALSE(fs::exists(t.dir.path / "victim"));  // no folder made for it
    CHECK(fs::exists(mine / "files" / "escaped.txt"));

    // A folder that cannot be reached says why, not "another disk".
    const TransferResult blocked = restore({(mine / "files" / "under-file.txt").string()});
    CHECK(blocked.errors == Names{"under-file.txt: Not a directory"});

    const TransferResult restored = restore(
        {(mine / "files" / "inside.txt").string(), (mine / "files" / "relative.txt").string()});
    CHECK(restored.errors.empty());
    CHECK(fs::exists(t.disk / "shots" / "inside.txt"));
    CHECK(fs::exists(t.disk / "shots" / "relative.txt"));
}

TEST_CASE("trash folder: a restore that would cross disks makes no folder first") {
    // A folder on /dev/shm, a tmpfs of its own, removed with everything in it.
    struct Other {
        fs::path path;

        Other() {
            std::string pattern = "/dev/shm/nordend-test-XXXXXX";
            if (mkdtemp(pattern.data()) != nullptr) {
                path = pattern;
            }
        }

        ~Other() {
            std::error_code ignored;
            fs::remove_all(path, ignored);
        }

        Other(const Other&) = delete;
        Other& operator=(const Other&) = delete;
        Other(Other&&) = delete;
        Other& operator=(Other&&) = delete;
    };

    const Other other;
    Trashes t;
    struct stat here{};
    struct stat there{};
    if (other.path.empty() || ::stat(t.dir.path.c_str(), &here) != 0 ||
        ::stat(other.path.c_str(), &there) != 0 || here.st_dev == there.st_dev) {
        MESSAGE("no /dev/shm of its own here: skipped");
        return;
    }
    // From the home trash, to a folder on another disk that is gone.
    Trashes::make(t.sources.home / "files" / "a.txt", "a");
    Trashes::make(t.sources.home / "info" / "a.txt.trashinfo",
                  "[Trash Info]\nPath=" + (other.path / "gone" / "a.txt").string() + "\n");
    // From the disk's trash: through a link on the disk that leads off it, and absolute.
    fs::create_directory_symlink(other.path, t.disk / "link");
    Trashes::make(t.disk_trash() / "files" / "b.txt", "b");
    Trashes::make(t.disk_trash() / "info" / "b.txt.trashinfo",
                  "[Trash Info]\nPath=link/made/b.txt\n");
    Trashes::make(t.disk_trash() / "files" / "c.txt", "c");
    Trashes::make(t.disk_trash() / "info" / "c.txt.trashinfo",
                  "[Trash Info]\nPath=" + (other.path / "away" / "c.txt").string() + "\n");

    const TransferResult result = restore({(t.sources.home / "files" / "a.txt").string(),
                                           (t.disk_trash() / "files" / "b.txt").string(),
                                           (t.disk_trash() / "files" / "c.txt").string()});
    CHECK(result.files_done == 0);
    CHECK(result.errors == Names{"a.txt: its folder is on another disk now: not copied back",
                                 "b.txt: its folder is on another disk now: not copied back",
                                 "c.txt: its folder is on another disk now: not copied back"});
    CHECK_FALSE(fs::exists(other.path / "gone"));
    CHECK_FALSE(fs::exists(other.path / "made"));
    CHECK_FALSE(fs::exists(other.path / "away"));
}

TEST_CASE("trash folder: a taken name asks; keep both renames the sidecars too") {
    Trashes t;
    Trashes::make(t.photos / "P1.ORF", "old");
    Trashes::make(t.photos / "P1.ORF.xmp", "old xmp");
    t.trash(t.photos, {"P1.ORF"});
    Trashes::make(t.photos / "P1.ORF", "new");
    const fs::path files = t.sources.home / "files";

    std::vector<Conflict> asked;
    CHECK(restore({(files / "P1.ORF").string()}, Resolution::skip, &asked).placed.empty());
    REQUIRE(asked.size() == 1);
    CHECK(asked[0].name == "P1.ORF");
    CHECK(asked[0].destination == t.photos);
    CHECK_FALSE(asked[0].merge);
    CHECK(fs::exists(files / "P1.ORF"));  // skipped: still in the trash

    const TransferResult both = restore({(files / "P1.ORF").string()}, Resolution::keep_both);
    CHECK(both.placed == Names{"P1 2.ORF"});
    CHECK(read_file(t.photos / "P1 2.ORF") == "old");
    CHECK(read_file(t.photos / "P1 2.ORF.xmp") == "old xmp");
    CHECK(read_file(t.photos / "P1.ORF") == "new");

    // Replace: a file over a file; never a folder.
    t.trash(t.photos, {"P1 2.ORF"});
    Trashes::make(t.photos / "P1 2.ORF", "in the way");
    CHECK(restore({(files / "P1 2.ORF").string()}, Resolution::replace).errors.empty());
    CHECK(read_file(t.photos / "P1 2.ORF") == "old");
    Trashes::make(t.photos / "Trip" / "a", "a");
    t.trash(t.photos, {"Trip"});
    fs::create_directories(t.photos / "Trip");
    CHECK(restore({(files / "Trip").string()}, Resolution::replace).errors ==
          Names{"Trip: a folder is not replaced; keep both or skip"});
    CHECK(fs::exists(files / "Trip"));
}

TEST_CASE("trash folder: the model lists every trash and follows changes") {
    Trashes t;
    Trashes::make(t.photos / "a.txt", "a");
    Trashes::make(t.disk / "shots" / "b.txt", "b");
    t.trash(t.photos, {"a.txt"});
    t.trash(t.disk / "shots", {"b.txt"});

    EventLoop loop;
    nordend::core::WorkerPool pool{loop, 2};
    nordend::fs::DirectoryWatcher watcher{loop};
    nordend::fs::DirectoryModel model{loop, pool, watcher, nordend::fs::MimeDatabase::load()};
    model.open(nordend::fs::trash_path());
    CHECK(model.is_trash());
    REQUIRE(run_until(loop, [&] { return !model.loading(); }));
    const auto names = [&] {
        Names out;
        for (const nordend::fs::Entry& entry : model.listing().entries()) {
            out.push_back(entry.name);
        }
        std::ranges::sort(out);
        return out;
    };
    CHECK(names() == Names{"a.txt", "b.txt"});
    REQUIRE(model.trashed("b.txt") != nullptr);
    CHECK(model.trashed("b.txt")->path == t.disk_trash() / "files" / "b.txt");
    CHECK(model.trashed("b.txt")->info.original == t.disk / "shots" / "b.txt");

    // Something trashed elsewhere comes in; something restored goes.
    Trashes::make(t.photos / "c.txt", "c");
    t.trash(t.photos, {"c.txt"});
    REQUIRE(run_until(loop, [&] { return names().size() == 3; }));
    CHECK(restore({(t.disk_trash() / "files" / "b.txt").string()}).errors.empty());
    REQUIRE(run_until(loop, [&] { return names() == Names{"a.txt", "c.txt"}; }));
}

TEST_CASE("trash folder: in the browser, Restore from the menu; nothing else is done there") {
    Trashes t;
    Trashes::make(t.photos / "a.txt", "a");
    Trashes::make(t.photos / "b.txt", "b");
    Trashes::make(t.photos / "P1.ORF", "raw");
    Trashes::make(t.photos / "P1.ORF.xmp", "xmp");
    t.trash(t.photos, {"a.txt", "b.txt", "P1.ORF"});

    EventLoop loop;
    nordend::core::WorkerPool pool{loop, 2};
    nordend::fs::DirectoryWatcher watcher{loop};
    Browser browser{loop,    pool,
                    watcher, nordend::fs::MimeDatabase::load(),
                    [] {},   [](nordend::ui::CursorShape /*shape*/) {}};
    browser.set_places({{.label = "Home", .path = t.home, .icon = "home"},
                        {.label = "Trash", .path = nordend::fs::trash_path(), .icon = "trash"}});
    browser.open(nordend::fs::trash_path());
    browser.set_mode(Browser::Mode::details);
    const auto settle = [&] { return run_until(loop, [&] { return !browser.loading(); }); };
    REQUIRE(settle());
    const auto trash_icon = [&] { return browser.sidebar().places().at(1).icon; };
    REQUIRE(run_until(loop, [&] { return trash_icon() == "trash-filled"; }));
    const std::shared_ptr<nordend::views::Folder> folder = browser.details().folder();
    REQUIRE(folder->is_trash());
    REQUIRE(folder->entries().size() == 4);
    const auto key = [](xkb_keysym_t keysym, nordend::ui::Modifiers modifiers = {}) {
        nordend::ui::KeyEvent event;
        event.keysym = keysym;
        event.modifiers = modifiers;
        return event;
    };

    // Nothing is made, renamed, pasted or trashed again; files are not opened from here. Delete
    // asks to delete for good; Escape keeps it.
    folder->select_name("a.txt");
    CHECK(browser.key(key(XKB_KEY_Delete), Browser::Clock::now()));
    REQUIRE(browser.confirm_dialog().is_open());
    CHECK(browser.confirm_dialog().title() == "Delete “a.txt” permanently?");
    REQUIRE(settle());
    CHECK(browser.key(key(XKB_KEY_Escape), Browser::Clock::now()));
    CHECK_FALSE(browser.confirm_dialog().is_open());
    REQUIRE(settle());
    CHECK(folder->entries().size() == 4);
    CHECK(browser.key(key(XKB_KEY_F2), Browser::Clock::now()));
    CHECK_FALSE(browser.name_editor().active());
    browser.status_bar().clear_message();
    browser.start_rename();
    CHECK(browser.status_bar().message() == "The trash only gives back: right click, Restore");
    CHECK_FALSE(browser.name_editor().active());
    browser.status_bar().clear_message();
    browser.name_editor().start(folder, std::vector<std::string>{"a.txt", "b.txt"}, false);
    browser.name_editor().confirm(true);
    CHECK(browser.status_bar().message() == "The trash only gives back: right click, Restore");
    CHECK_FALSE(browser.name_editor().active());
    browser.status_bar().clear_message();
    browser.rename_entries({{.from = "a.txt", .to = "x.txt"}});
    CHECK(browser.status_bar().message() == "The trash only gives back: right click, Restore");
    CHECK(browser.key(key(XKB_KEY_Return), Browser::Clock::now()));
    CHECK(browser.status_bar().message() == "Restore it first to open it");
    folder->set_cursor(std::nullopt);
    CHECK(browser.key(key(XKB_KEY_Menu), Browser::Clock::now()));
    REQUIRE(browser.context_menu().is_open());  // on empty space: only Empty Trash
    REQUIRE(browser.context_menu().items().size() == 1);
    CHECK(browser.context_menu().items()[0].id == "empty_trash");
    CHECK(browser.key(key(XKB_KEY_Escape), Browser::Clock::now()));

    // The menu on an item: Restore. The photo comes back with its sidecar; the cursor goes on.
    folder->select_name("P1.ORF");
    CHECK(browser.key(key(XKB_KEY_Menu), Browser::Clock::now()));
    REQUIRE(browser.context_menu().is_open());
    REQUIRE(browser.context_menu().items().size() == 2);
    CHECK(browser.context_menu().items()[0].id == "restore");
    CHECK(browser.context_menu().items()[1].id == "erase");
    CHECK(browser.key(key(XKB_KEY_Return), Browser::Clock::now()));
    REQUIRE(settle());
    CHECK(listing(t.photos) == Names{"P1.ORF", "P1.ORF.xmp"});
    CHECK(browser.status_bar().message() == "Restored “P1.ORF” with 1 darktable sidecar");
    REQUIRE(run_until(loop, [&] { return folder->entries().size() == 2; }));

    // The last ones: the trash is empty, and its icon says so.
    browser.context_menu().close();
    folder->select_all();
    browser.restore();
    REQUIRE(settle());
    CHECK(listing(t.photos) == Names{"P1.ORF", "P1.ORF.xmp", "a.txt", "b.txt"});
    REQUIRE(run_until(loop, [&] { return trash_icon() == "trash"; }));
    // The view's folder reads the trash on its own: it may follow a moment later.
    CHECK(run_until(loop, [&] { return folder->entries().empty(); }));
}

TEST_CASE("trash folder: the disks' trashes are found from the mount table") {
    CHECK(
        nordend::fs::mount_points("36 25 8:0 / / rw - ext4 /dev/a rw\n"
                                  "38 27 8:1 / /run/media/me/My\\040Disk rw - ext4 /dev/b rw\n") ==
        std::vector<fs::path>{"/", "/run/media/me/My Disk"});
    // The real table: /proc reports a size of 0, so a sized read would find nothing.
    const std::vector<fs::path> points =
        nordend::fs::mount_points(nordend::fs::read_proc_file("/proc/self/mountinfo"));
    CHECK(std::ranges::find(points, fs::path{"/"}) != points.end());
    CHECK(std::ranges::find(points, fs::path{"/proc"}) == points.end());
}

TEST_CASE("trash folder: system, unmounted automount and network mounts are not looked into") {
    const std::vector<fs::path> points = nordend::fs::mount_points(
        "22 1 0:21 / / rw,relatime shared:1 - ext4 /dev/nvme0n1p2 rw\n"
        "23 22 0:22 / /proc rw,nosuid shared:13 - proc proc rw\n"
        "24 22 0:23 / /sys rw,nosuid shared:2 - sysfs sysfs rw,seclabel\n"
        "25 24 0:24 / /sys/fs/cgroup rw shared:4 - cgroup2 cgroup2 rw\n"
        "26 22 0:5 / /dev rw,nosuid shared:8 - devtmpfs devtmpfs rw\n"
        "27 22 0:25 / /dev/shm rw shared:9 - tmpfs tmpfs rw\n"
        "28 24 0:26 / /sys/fs/selinux rw shared:3 - selinuxfs selinuxfs rw\n"
        // Automounts: one never used (autofs alone), one mounted (a second line, kept).
        "29 23 0:37 / /proc/sys/fs/binfmt_misc rw - autofs systemd-1 rw,fd=44\n"
        "30 22 0:38 / /efi rw - autofs systemd-1 rw,fd=45\n"
        "31 30 259:1 / /efi rw - vfat /dev/nvme0n1p1 rw\n"
        "32 22 0:40 / /mnt/backup rw - autofs systemd-1 rw,fd=46\n"
        "39 22 0:45 / /mnt/share rw - nfs4 server:/export rw\n"
        "33 22 0:41 / /run/user/1000/doc rw - fuse.portal portal rw\n"
        "34 22 0:42 / /home/me/remote rw - fuse.sshfs me@host:/ rw\n"
        "35 22 0:43 / /mnt/smb rw - cifs //host/share rw\n"
        "37 22 8:17 / /run/media/me/My\\040Disk rw - ext4 /dev/sdb1 rw\n"
        "38 22 0:44 / /var/lib/containers/overlay rw - overlay overlay rw\n");
    // tmpfs and overlay can hold a trash: Nordend trashes there.
    CHECK(points == std::vector<fs::path>{"/", "/dev/shm", "/efi", "/run/media/me/My Disk",
                                          "/var/lib/containers/overlay"});
}

TEST_CASE("trash folder: restoring with Replace trades places, and undo trades back") {
    Trashes t;
    Trashes::make(t.photos / "P1.ORF", "old");
    t.trash(t.photos, {"P1.ORF"});
    Trashes::make(t.photos / "P1.ORF", "current");
    const fs::path files = t.sources.home / "files";

    const TransferResult result = restore({(files / "P1.ORF").string()}, Resolution::replace);
    CHECK(result.errors.empty());
    CHECK(result.placed == Names{"P1.ORF"});
    CHECK(result.replaced == 0);
    CHECK(result.items.empty());
    REQUIRE(result.kept.size() == 1);
    CHECK(read_file(t.photos / "P1.ORF") == "old");
    CHECK(read_file(files / "P1.ORF") == "current");

    // In Browser: Ctrl+Z after Restore + Replace brings the newer file back.
    Trashes::make(t.photos / "a.txt", "trashed version");
    t.trash(t.photos, {"a.txt"});
    Trashes::make(t.photos / "a.txt", "newer version");

    EventLoop loop;
    nordend::core::WorkerPool pool{loop, 2};
    nordend::fs::DirectoryWatcher watcher{loop};
    Browser browser{loop,    pool,
                    watcher, nordend::fs::MimeDatabase::load(),
                    [] {},   [](nordend::ui::CursorShape /*shape*/) {}};
    browser.set_home_trash(t.sources.home);
    browser.open(nordend::fs::trash_path());
    browser.set_mode(Browser::Mode::details);
    REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
    const std::shared_ptr<nordend::views::Folder> folder = browser.details().folder();
    REQUIRE(run_until(loop, [&] { return !folder->entries().empty(); }));
    folder->select_name("a.txt");
    browser.restore();
    REQUIRE(run_until(loop, [&] { return browser.conflict_dialog().is_open(); }));
    nordend::ui::KeyEvent r;
    r.keysym = XKB_KEY_r;
    CHECK(browser.key(r, Browser::Clock::now()));
    REQUIRE(
        run_until(loop, [&] { return !browser.loading() && browser.transfers_pending() == 0; }));
    CHECK(read_file(t.photos / "a.txt") == "trashed version");

    nordend::ui::KeyEvent undo;
    undo.keysym = XKB_KEY_z;
    undo.modifiers = {.ctrl = true};
    CHECK(browser.key(undo, Browser::Clock::now()));
    REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
    CHECK(browser.status_bar().message() == "Undone: 1 replaced file is back");
    CHECK(read_file(t.photos / "a.txt") == "newer version");
    CHECK(read_file(files / "a.txt") == "trashed version");
}

TEST_CASE(
    "trash folder: restoring over an orphan sidecar names it, keeps it and refuses a "
    "folder") {
    Trashes t;
    Trashes::make(t.photos / "P1.ORF", "raw");
    Trashes::make(t.photos / "P1.ORF.xmp", "trashed xmp");
    t.trash(t.photos, {"P1.ORF"});
    Trashes::make(t.photos / "P1.ORF.xmp", "orphan xmp");
    const fs::path files = t.sources.home / "files";

    std::vector<Conflict> asked;
    const TransferResult replaced =
        restore({(files / "P1.ORF").string()}, Resolution::replace, &asked);
    CHECK(replaced.errors.empty());
    REQUIRE(asked.size() == 1);
    CHECK(asked[0].name == "P1.ORF.xmp");
    CHECK_FALSE(asked[0].target_directory);
    CHECK(replaced.replaced == 0);
    CHECK(replaced.items.empty());
    CHECK(replaced.kept.size() == 2);
    CHECK(read_file(files / "P1.ORF.xmp") == "orphan xmp");
    CHECK(read_file(t.photos / "P1.ORF") == "raw");
    CHECK(read_file(t.photos / "P1.ORF.xmp") == "trashed xmp");

    // A folder taking the sidecar's name: marked target_directory and refused on Replace.
    fs::remove(files / "P1.ORF.xmp");
    fs::remove(t.sources.home / "info/P1.ORF.xmp.trashinfo");
    t.trash(t.photos, {"P1.ORF"});
    fs::create_directories(t.photos / "P1.ORF.xmp");
    Trashes::make(t.photos / "P1.ORF.xmp" / "keep.txt", "keep");
    asked.clear();
    const TransferResult blocked =
        restore({(files / "P1.ORF").string()}, Resolution::replace, &asked);
    REQUIRE(asked.size() == 1);
    CHECK(asked[0].name == "P1.ORF.xmp");
    CHECK(asked[0].target_directory);
    CHECK_FALSE(blocked.errors.empty());
    CHECK_FALSE(fs::exists(t.photos / "P1.ORF"));
    CHECK(read_file(t.photos / "P1.ORF.xmp" / "keep.txt") == "keep");
}

TEST_CASE("trash: sidecars pair with the closest photo by DeletionDate and files/ name") {
    const auto set_info = [](const fs::path& trash_dir, const fs::path& item,
                             const fs::path& original, std::string_view date) {
        const fs::path info = trash_dir / "info" / (item.filename().string() + ".trashinfo");
        std::ofstream{info} << "[Trash Info]\nPath=" << original.string()
                            << "\nDeletionDate=" << date << "\n";
    };
    const auto erase_trashed = [](const Names& paths) {
        return nordend::fs::run_erase({.kind = TransferKind::erase,
                                       .source = nordend::fs::trash_path(),
                                       .names = paths,
                                       .destination = {}},
                                      CancelToken{}, {});
    };
    const auto put_pair = [](const Trashes& t, std::string_view tag, bool with_xmp,
                             bool with_dup = false) {
        Trashes::make(t.photos / "photo.jpg", std::string{tag} + " photo");
        if (with_xmp) {
            Trashes::make(t.photos / "photo.jpg.xmp", std::string{tag} + " edits");
        }
        if (with_dup) {
            Trashes::make(t.photos / "photo_01.jpg.xmp", std::string{tag} + " dup");
        }
        const TransferResult r = nordend::fs::run_trash({.kind = TransferKind::trash,
                                                         .source = t.photos,
                                                         .names = {"photo.jpg"},
                                                         .destination = t.sources.home},
                                                        CancelToken{}, {});
        REQUIRE(r.errors.empty());
        REQUIRE(r.items.size() == 1);
        return r.items.front().to;
    };
    const auto set_round_date = [&](const Trashes& t, std::string_view tag, std::string_view date) {
        for (const fs::directory_entry& e : fs::directory_iterator{t.sources.home / "files"}) {
            const std::string body = read_file(e.path());
            if (!body.starts_with(tag)) {
                continue;
            }
            const std::string name = e.path().filename().string();
            const fs::path orig = name.contains("_01")
                                      ? t.photos / "photo_01.jpg.xmp"
                                      : (name.ends_with(".xmp") ? t.photos / "photo.jpg.xmp"
                                                                : t.photos / "photo.jpg");
            set_info(t.sources.home, e.path(), orig, date);
        }
    };

    SUBCASE("different dates: restore OLD then NEW without false error") {
        Trashes t;
        const fs::path old_photo = put_pair(t, "OLD", true);
        const fs::path new_photo = put_pair(t, "NEW", true);
        set_round_date(t, "OLD", "2026-12-01T10:00:00");
        set_round_date(t, "NEW", "2026-12-02T10:00:00");

        const TransferResult r1 = restore({old_photo.string()});
        CHECK(r1.errors.empty());
        CHECK(r1.files_done == 2);
        CHECK(read_file(t.photos / "photo.jpg") == "OLD photo");
        CHECK(read_file(t.photos / "photo.jpg.xmp") == "OLD edits");
        CHECK(listing(t.sources.home / "files").size() == 2);

        const TransferResult r2 = restore({new_photo.string()}, Resolution::keep_both);
        CHECK(r2.errors.empty());
        CHECK(r2.files_done == 2);
        CHECK(read_file(t.photos / "photo 2.jpg") == "NEW photo");
        CHECK(read_file(t.photos / "photo 2.jpg.xmp") == "NEW edits");
        CHECK(listing(t.sources.home / "files").empty());
    }

    SUBCASE("different dates: restore NEW first then OLD (undo order)") {
        Trashes t;
        const fs::path old_photo = put_pair(t, "OLD", true);
        const fs::path new_photo = put_pair(t, "NEW", true);
        set_round_date(t, "OLD", "2026-12-01T10:00:00");
        set_round_date(t, "NEW", "2026-12-02T10:00:00");

        const TransferResult r1 = restore({new_photo.string()});
        CHECK(r1.errors.empty());
        CHECK(read_file(t.photos / "photo.jpg") == "NEW photo");
        CHECK(read_file(t.photos / "photo.jpg.xmp") == "NEW edits");
        fs::remove(t.photos / "photo.jpg");
        fs::remove(t.photos / "photo.jpg.xmp");

        const TransferResult r2 = restore({old_photo.string()});
        CHECK(r2.errors.empty());
        CHECK(read_file(t.photos / "photo.jpg") == "OLD photo");
        CHECK(read_file(t.photos / "photo.jpg.xmp") == "OLD edits");
        CHECK(listing(t.sources.home / "files").empty());
    }

    SUBCASE("different dates: permanent delete of OLD keeps NEW's sidecar, and vice versa") {
        for (const bool delete_old : {true, false}) {
            CAPTURE(delete_old);
            Trashes t;
            const fs::path old_photo = put_pair(t, "OLD", true);
            const fs::path new_photo = put_pair(t, "NEW", true);
            set_round_date(t, "OLD", "2026-12-01T10:00:00");
            set_round_date(t, "NEW", "2026-12-02T10:00:00");

            const TransferResult r = erase_trashed({(delete_old ? old_photo : new_photo).string()});
            CHECK(r.errors.empty());
            CHECK(r.erased.size() == 1);
            CHECK(r.files_done == 2);
            const fs::path files = t.sources.home / "files";
            const Names left = listing(files);
            REQUIRE(left.size() == 2);
            const std::string expect = delete_old ? "NEW" : "OLD";
            for (const std::string& name : left) {
                CHECK(read_file(files / name).starts_with(expect));
            }
        }
    }

    SUBCASE("same second: tie broken by files/ name, including darktable duplicates") {
        for (const bool erase : {false, true}) {
            for (const bool pick_old : {true, false}) {
                CAPTURE(erase);
                CAPTURE(pick_old);
                Trashes t;
                const fs::path old_photo = put_pair(t, "OLD", true, true);
                const fs::path new_photo = put_pair(t, "NEW", true, true);
                set_round_date(t, "OLD", "2026-12-01T10:00:00");
                set_round_date(t, "NEW", "2026-12-01T10:00:00");

                const fs::path chosen = pick_old ? old_photo : new_photo;
                const TransferResult r =
                    erase ? erase_trashed({chosen.string()}) : restore({chosen.string()});
                CHECK(r.errors.empty());
                CHECK(r.files_done == 3);
                if (!erase) {
                    const std::string chosen_tag = pick_old ? "OLD" : "NEW";
                    CHECK(read_file(t.photos / "photo.jpg") == chosen_tag + " photo");
                    CHECK(read_file(t.photos / "photo.jpg.xmp") == chosen_tag + " edits");
                    CHECK(read_file(t.photos / "photo_01.jpg.xmp") == chosen_tag + " dup");
                }
                const fs::path files = t.sources.home / "files";
                const Names left = listing(files);
                REQUIRE(left.size() == 3);
                const std::string expect = pick_old ? "NEW" : "OLD";
                for (const std::string& name : left) {
                    CHECK(read_file(files / name).starts_with(expect));
                }
            }
        }
    }

    SUBCASE("sidecar only on one photo: the other photo never takes or deletes it") {
        for (const bool erase : {false, true}) {
            CAPTURE(erase);
            Trashes t;
            const fs::path old_photo = put_pair(t, "OLD", false);
            const fs::path new_photo = put_pair(t, "NEW", true);
            set_round_date(t, "OLD", "2026-12-01T10:00:00");
            set_round_date(t, "NEW", "2026-12-02T10:00:00");

            const TransferResult r =
                erase ? erase_trashed({old_photo.string()}) : restore({old_photo.string()});
            CHECK(r.errors.empty());
            CHECK(r.files_done == 1);
            if (!erase) {
                CHECK(read_file(t.photos / "photo.jpg") == "OLD photo");
                CHECK_FALSE(fs::exists(t.photos / "photo.jpg.xmp"));
            }
            const fs::path files = t.sources.home / "files";
            const Names left = listing(files);
            REQUIRE(left.size() == 2);
            for (const std::string& name : left) {
                CHECK(read_file(files / name).starts_with("NEW"));
            }
        }
    }

    SUBCASE("both photos selected together: restore and erase each take their own sidecar") {
        {
            Trashes t;
            const fs::path old_photo = put_pair(t, "OLD", true);
            const fs::path new_photo = put_pair(t, "NEW", true);
            set_round_date(t, "OLD", "2026-12-01T10:00:00");
            set_round_date(t, "NEW", "2026-12-02T10:00:00");

            const TransferResult r =
                restore({old_photo.string(), new_photo.string()}, Resolution::keep_both);
            CHECK(r.errors.empty());
            CHECK(r.files_done == 4);
            CHECK(read_file(t.photos / "photo.jpg") == "OLD photo");
            CHECK(read_file(t.photos / "photo.jpg.xmp") == "OLD edits");
            CHECK(read_file(t.photos / "photo 2.jpg") == "NEW photo");
            CHECK(read_file(t.photos / "photo 2.jpg.xmp") == "NEW edits");
            CHECK(listing(t.sources.home / "files").empty());
        }
        {
            Trashes t;
            const fs::path old_photo = put_pair(t, "OLD", true);
            const fs::path new_photo = put_pair(t, "NEW", true);
            set_round_date(t, "OLD", "2026-12-01T10:00:00");
            set_round_date(t, "NEW", "2026-12-02T10:00:00");

            const TransferResult r = erase_trashed({old_photo.string(), new_photo.string()});
            CHECK(r.errors.empty());
            CHECK(r.erased.size() == 2);
            CHECK(r.files_done == 4);
            CHECK(listing(t.sources.home / "files").empty());
        }
    }

    SUBCASE("unresolvable tie leaves the sidecar in the trash on permanent delete") {
        Trashes t;
        const fs::path files = t.sources.home / "files";
        const fs::path info = t.sources.home / "info";
        fs::create_directories(files);
        fs::create_directories(info);
        Trashes::make(files / "aaa", "first photo");
        Trashes::make(files / "bbb", "second photo");
        Trashes::make(files / "ccc", "ambiguous edits");
        set_info(t.sources.home, files / "aaa", t.photos / "photo.jpg", "2026-12-01T10:00:00");
        set_info(t.sources.home, files / "bbb", t.photos / "photo.jpg", "2026-12-01T10:00:00");
        set_info(t.sources.home, files / "ccc", t.photos / "photo.jpg.xmp", "2026-12-01T10:00:00");

        const TransferResult r = erase_trashed({(files / "aaa").string()});
        CHECK(r.errors.empty());
        CHECK(r.files_done == 1);
        CHECK(listing(files) == Names{"bbb", "ccc"});
    }

    SUBCASE("two sidecars closer to NEW never spill over to OLD") {
        Trashes t;
        const fs::path files = t.sources.home / "files";
        const fs::path info = t.sources.home / "info";
        fs::create_directories(files);
        fs::create_directories(info);
        Trashes::make(files / "photo.jpg", "OLD photo");
        Trashes::make(files / "photo.2.jpg", "NEW photo");
        Trashes::make(files / "photo.jpg.xmp", "NEW edits 1");
        Trashes::make(files / "photo.2.jpg.xmp", "NEW edits 2");
        set_info(t.sources.home, files / "photo.jpg", t.photos / "photo.jpg",
                 "2026-12-01T10:00:00");
        set_info(t.sources.home, files / "photo.2.jpg", t.photos / "photo.jpg",
                 "2026-12-02T12:00:00");
        set_info(t.sources.home, files / "photo.jpg.xmp", t.photos / "photo.jpg.xmp",
                 "2026-12-02T12:00:00");
        set_info(t.sources.home, files / "photo.2.jpg.xmp", t.photos / "photo.jpg.xmp",
                 "2026-12-02T12:00:10");

        const TransferResult r_old = restore({(files / "photo.jpg").string()});
        CHECK(r_old.errors.empty());
        CHECK(r_old.files_done == 1);
        CHECK(read_file(t.photos / "photo.jpg") == "OLD photo");
        CHECK_FALSE(fs::exists(t.photos / "photo.jpg.xmp"));

        const TransferResult r_new =
            restore({(files / "photo.2.jpg").string()}, Resolution::keep_both);
        CHECK(r_new.errors.empty());
        CHECK(r_new.files_done == 2);
        CHECK(read_file(t.photos / "photo 2.jpg") == "NEW photo");
        CHECK(read_file(t.photos / "photo 2.jpg.xmp") == "NEW edits 1");
        CHECK(listing(files) == Names{"photo.2.jpg.xmp"});
    }

    SUBCASE("single photo still takes a sidecar trashed separately with another date") {
        Trashes t;
        const fs::path files = t.sources.home / "files";
        const fs::path info = t.sources.home / "info";
        fs::create_directories(files);
        fs::create_directories(info);
        Trashes::make(files / "photo.jpg", "only photo");
        Trashes::make(files / "photo.2.jpg.xmp", "separate edits");
        set_info(t.sources.home, files / "photo.jpg", t.photos / "photo.jpg",
                 "2026-12-01T10:00:00");
        set_info(t.sources.home, files / "photo.2.jpg.xmp", t.photos / "photo.jpg.xmp",
                 "2026-12-05T15:00:00");

        const TransferResult r = restore({(files / "photo.jpg").string()});
        CHECK(r.errors.empty());
        CHECK(r.files_done == 2);
        CHECK(read_file(t.photos / "photo.jpg") == "only photo");
        CHECK(read_file(t.photos / "photo.jpg.xmp") == "separate edits");
        CHECK(listing(files).empty());
    }
}

TEST_CASE("trash: two versions of a file restored together never replace each other") {
    const auto trashed_from = [](const fs::path& item, const fs::path& original,
                                 std::string_view date) {
        std::ofstream{item.parent_path().parent_path() / "info" /
                      (item.filename().string() + ".trashinfo")}
            << "[Trash Info]\nPath=" << original.string() << "\nDeletionDate=" << date << "\n";
    };
    // The second time, the same folder is named through a link.
    for (const bool alias : {false, true}) {
        CAPTURE(alias);
        Trashes t;
        const fs::path files = t.sources.home / "files";
        fs::create_directories(files);
        fs::create_directories(t.sources.home / "info");
        const fs::path other = t.photos.parent_path() / "alias";
        fs::create_directory_symlink(t.photos, other);
        Trashes::make(files / "a.jpg", "version 1");
        Trashes::make(files / "a.jpg.xmp", "edits 1");
        Trashes::make(files / "a.2.jpg", "version 2");
        Trashes::make(files / "a.2.jpg.xmp", "edits 2");
        const fs::path second = alias ? other : t.photos;
        trashed_from(files / "a.jpg", t.photos / "a.jpg", "2026-12-01T10:00:00");
        trashed_from(files / "a.jpg.xmp", t.photos / "a.jpg.xmp", "2026-12-01T10:00:00");
        trashed_from(files / "a.2.jpg", second / "a.jpg", "2026-12-05T10:00:00");
        trashed_from(files / "a.2.jpg.xmp", second / "a.jpg.xmp", "2026-12-05T10:00:00");

        const TransferResult r = restore({(files / "a.jpg").string(), (files / "a.2.jpg").string()},
                                         Resolution::replace);
        CHECK(r.errors.empty());
        CHECK(r.replaced == 0);
        CHECK(r.files_done == 4);
        CHECK(r.placed == Names{"a.jpg", "a 2.jpg"});
        CHECK(read_file(t.photos / "a.jpg") == "version 1");
        CHECK(read_file(t.photos / "a.jpg.xmp") == "edits 1");
        CHECK(read_file(t.photos / "a 2.jpg") == "version 2");
        CHECK(read_file(t.photos / "a 2.jpg.xmp") == "edits 2");
        CHECK(listing(files).empty());
    }
}

TEST_CASE("trash: folder and file from inside it restored together stay separate") {
    const auto trashed_from = [](const fs::path& item, const fs::path& original,
                                 std::string_view date) {
        std::ofstream{item.parent_path().parent_path() / "info" /
                      (item.filename().string() + ".trashinfo")}
            << "[Trash Info]\nPath=" << original.string() << "\nDeletionDate=" << date << "\n";
    };

    // Folder restored first, then a file (with sidecar) from inside it — directly or via a link.
    for (const int alias : {0, 1, 2}) {
        CAPTURE(alias);
        Trashes t;
        const fs::path files = t.sources.home / "files";
        fs::create_directories(files);
        fs::create_directories(t.sources.home / "info");
        const fs::path parent_link = t.photos.parent_path() / "photos-link";
        const fs::path sub_link = t.photos.parent_path() / "sub-link";
        fs::create_directory_symlink(t.photos, parent_link);
        fs::create_directory_symlink(t.photos / "a_dir" / "sub", sub_link);

        Trashes::make(files / "a_dir" / "sub" / "z.jpg", "folder version");
        Trashes::make(files / "a_dir" / "sub" / "z.jpg.xmp", "folder edits");
        Trashes::make(files / "z.jpg", "file version");
        Trashes::make(files / "z.jpg.xmp", "file edits");
        trashed_from(files / "a_dir", t.photos / "a_dir", "2026-12-05T10:00:00");
        const fs::path file_dir = alias == 0   ? (t.photos / "a_dir" / "sub")
                                  : alias == 1 ? (parent_link / "a_dir" / "sub")
                                               : sub_link;
        trashed_from(files / "z.jpg", file_dir / "z.jpg", "2026-12-01T10:00:00");
        trashed_from(files / "z.jpg.xmp", file_dir / "z.jpg.xmp", "2026-12-01T10:00:00");

        std::vector<Conflict> asked;
        const TransferResult r = restore({(files / "a_dir").string(), (files / "z.jpg").string()},
                                         Resolution::replace, &asked);
        CHECK(asked.empty());
        CHECK(r.errors.empty());
        CHECK(r.replaced == 0);
        CHECK(r.files_done == 3);
        CHECK(r.placed == Names{"a_dir", "z 2.jpg"});
        CHECK(read_file(t.photos / "a_dir" / "sub" / "z.jpg") == "folder version");
        CHECK(read_file(t.photos / "a_dir" / "sub" / "z.jpg.xmp") == "folder edits");
        CHECK(read_file(t.photos / "a_dir" / "sub" / "z 2.jpg") == "file version");
        CHECK(read_file(t.photos / "a_dir" / "sub" / "z 2.jpg.xmp") == "file edits");
        CHECK(listing(files).empty());
    }

    // File restored first (make_folders creates the parent), then the folder itself.
    for (const bool alias : {false, true}) {
        CAPTURE(alias);
        Trashes t;
        const fs::path files = t.sources.home / "files";
        fs::create_directories(files);
        fs::create_directories(t.sources.home / "info");
        const fs::path parent_link = t.photos.parent_path() / "photos-link";
        fs::create_directory_symlink(t.photos, parent_link);

        Trashes::make(files / "a.jpg", "file version");
        Trashes::make(files / "a.jpg.xmp", "file edits");
        Trashes::make(files / "z_dir" / "sub" / "a.jpg", "folder version");
        trashed_from(files / "a.jpg", t.photos / "z_dir" / "sub" / "a.jpg", "2026-12-01T10:00:00");
        trashed_from(files / "a.jpg.xmp", t.photos / "z_dir" / "sub" / "a.jpg.xmp",
                     "2026-12-01T10:00:00");
        trashed_from(files / "z_dir", (alias ? parent_link : t.photos) / "z_dir",
                     "2026-12-05T10:00:00");

        std::vector<Conflict> asked;
        const TransferResult r = restore({(files / "a.jpg").string(), (files / "z_dir").string()},
                                         Resolution::replace, &asked);
        CHECK(asked.empty());
        CHECK(r.errors.empty());
        CHECK(r.replaced == 0);
        CHECK(r.files_done == 3);
        CHECK(r.placed == Names{"a.jpg", "z_dir 2"});
        CHECK(read_file(t.photos / "z_dir" / "sub" / "a.jpg") == "file version");
        CHECK(read_file(t.photos / "z_dir" / "sub" / "a.jpg.xmp") == "file edits");
        CHECK(read_file(t.photos / "z_dir 2" / "sub" / "a.jpg") == "folder version");
        CHECK(listing(files).empty());
    }

    // A folder that already existed before the restore is not own: conflict still asks.
    {
        Trashes t;
        const fs::path files = t.sources.home / "files";
        fs::create_directories(files);
        fs::create_directories(t.sources.home / "info");
        Trashes::make(t.photos / "kept" / "old.txt", "pre-existing");

        Trashes::make(files / "fresh.txt", "new file");
        Trashes::make(files / "kept" / "inside.txt", "trashed folder");
        trashed_from(files / "fresh.txt", t.photos / "kept" / "fresh.txt", "2026-12-01T10:00:00");
        trashed_from(files / "kept", t.photos / "kept", "2026-12-05T10:00:00");

        std::vector<Conflict> asked;
        const TransferResult r = restore(
            {(files / "fresh.txt").string(), (files / "kept").string()}, Resolution::skip, &asked);
        REQUIRE(asked.size() == 1);
        CHECK(asked[0].name == "kept");
        CHECK(asked[0].directory);
        CHECK(asked[0].target_directory);
        CHECK(r.errors.empty());
        CHECK(r.placed == Names{"fresh.txt"});
        CHECK(read_file(t.photos / "kept" / "old.txt") == "pre-existing");
        CHECK(read_file(t.photos / "kept" / "fresh.txt") == "new file");
        CHECK(fs::exists(files / "kept" / "inside.txt"));
    }
}

TEST_CASE("trash: restoring a hard link with Replace removes only the trash entry") {
    const auto trashed_from = [](const fs::path& item, const fs::path& original) {
        std::ofstream{item.parent_path().parent_path() / "info" /
                      (item.filename().string() + ".trashinfo")}
            << "[Trash Info]\nPath=" << original.string() << "\nDeletionDate=2026-12-01T10:00:00\n";
    };

    // Two distinct hard links in different folders: the trash entry is unlinked, target stays.
    {
        Trashes t;
        const fs::path files = t.sources.home / "files";
        const fs::path info = t.sources.home / "info";
        fs::create_directories(files);
        fs::create_directories(info);
        Trashes::make(t.photos / "shared.txt", "shared data");
        fs::create_hard_link(t.photos / "shared.txt", files / "shared.txt");
        trashed_from(files / "shared.txt", t.photos / "shared.txt");

        const TransferResult r = restore({(files / "shared.txt").string()}, Resolution::replace);
        CHECK(r.errors.empty());
        CHECK(r.placed == Names{"shared.txt"});
        CHECK(r.replaced == 1);
        CHECK(r.files_done == 1);
        CHECK(read_file(t.photos / "shared.txt") == "shared data");
        CHECK(listing(files).empty());
        CHECK(listing(info).empty());
    }

    // Same directory entry reached through a symlinked folder: refused so the file is never lost.
    for (const bool extra_link : {false, true}) {
        CAPTURE(extra_link);
        Trashes t;
        const fs::path files = t.sources.home / "files";
        const fs::path info = t.sources.home / "info";
        fs::create_directories(files);
        fs::create_directories(info);
        Trashes::make(files / "only.txt", "only copy");
        if (extra_link) {
            fs::create_hard_link(files / "only.txt", t.photos / "other.txt");
        }
        const fs::path alias = t.photos / "trash-files-link";
        fs::create_directory_symlink(files, alias);
        trashed_from(files / "only.txt", alias / "only.txt");

        const TransferResult r = restore({(files / "only.txt").string()}, Resolution::replace);
        CHECK_FALSE(r.errors.empty());
        CHECK(r.placed.empty());
        CHECK(r.files_done == 0);
        CHECK(read_file(files / "only.txt") == "only copy");
        CHECK(fs::exists(info / "only.txt.trashinfo"));
    }
}

TEST_CASE("trash: restoring a link with Replace refuses when it leads to the replaced file") {
    for (const int mode : {0, 1, 2, 3}) {
        CAPTURE(mode);
        Trashes t;
        const fs::path w = t.photos / "w";
        fs::create_directories(w);
        Trashes::make(w / "link.txt", "the only copy");
        const fs::path files = t.sources.home / "files";
        const fs::path info = t.sources.home / "info";
        fs::create_directories(files);
        fs::create_directories(info);
        if (mode == 0) {
            fs::create_symlink(w / "link.txt", files / "link.txt");
        } else if (mode == 1) {
            fs::create_symlink("link.txt", files / "link.txt");
        } else if (mode == 2) {
            fs::create_symlink("../w/link.txt", files / "link.txt");
        } else {
            fs::create_symlink("link.txt", w / "mid.txt");
            fs::create_symlink("mid.txt", files / "link.txt");
        }
        std::ofstream{info / "link.txt.trashinfo"}
            << "[Trash Info]\nPath=" << (w / "link.txt").string()
            << "\nDeletionDate=2026-12-01T10:00:00\n";

        const TransferResult r = restore({(files / "link.txt").string()}, Resolution::replace);
        CHECK(r.placed.empty());
        CHECK(r.files_done == 0);
        CHECK(r.replaced == 0);
        CHECK(r.errors == Names{"link.txt: the link leads to what it would replace"});
        CHECK_FALSE(fs::is_symlink(w / "link.txt"));
        CHECK(read_file(w / "link.txt") == "the only copy");
        CHECK(fs::is_symlink(files / "link.txt"));
    }

    // Restoring a link to another file with Replace still works.
    {
        Trashes t;
        const fs::path w = t.photos / "w";
        fs::create_directories(w);
        Trashes::make(w / "link.txt", "old");
        Trashes::make(w / "other.txt", "kept");
        const fs::path files = t.sources.home / "files";
        const fs::path info = t.sources.home / "info";
        fs::create_directories(files);
        fs::create_directories(info);
        fs::create_symlink("other.txt", files / "link.txt");
        std::ofstream{info / "link.txt.trashinfo"}
            << "[Trash Info]\nPath=" << (w / "link.txt").string()
            << "\nDeletionDate=2026-12-01T10:00:00\n";

        const TransferResult r = restore({(files / "link.txt").string()}, Resolution::replace);
        CHECK(r.errors.empty());
        CHECK(r.placed == Names{"link.txt"});
        CHECK(r.kept.size() == 1);
        CHECK(read_file(files / "link.txt") == "old");
        CHECK(fs::is_symlink(w / "link.txt"));
        CHECK(read_file(w / "link.txt") == "kept");
    }
}

TEST_CASE("trash: sidecar tie needs matching counts and missing dates disable date matching") {
    const auto set_info = [](const fs::path& trash_dir, const fs::path& item,
                             const fs::path& original, std::string_view date) {
        const fs::path info = trash_dir / "info" / (item.filename().string() + ".trashinfo");
        std::ofstream out{info};
        out << "[Trash Info]\nPath=" << original.string() << "\n";
        if (!date.empty()) {
            out << "DeletionDate=" << date << "\n";
        }
    };
    const auto erase_trashed = [](const Names& paths) {
        return nordend::fs::run_erase({.kind = TransferKind::erase,
                                       .source = nordend::fs::trash_path(),
                                       .names = paths,
                                       .destination = {}},
                                      CancelToken{}, {});
    };

    const std::string t1 = "2026-12-01T10:00:00";
    const std::string t2 = "2026-12-02T10:00:00";

    // Older photo had no .xmp, so newer photo's .xmp took the matching free name "photo.jpg.xmp".
    // When dates tie or any photo/.xmp lacks a valid date, the lone .xmp must stay in the trash.
    struct Case {
        const char* label;
        std::string old_date;
        std::string new_date;
        std::string xmp_date;
    };

    for (const Case& c : {
             Case{"same second", t1, t1, t1},
             Case{"no dates", "", "", ""},
             Case{"new pair undated", t1, "", ""},
             Case{"new photo undated, its xmp dated", t1, "", t2},
             Case{"xmp undated", t1, t2, ""},
             Case{"bad date on new photo", t1, "not-a-date", t2},
         }) {
        for (const bool erase : {true, false}) {
            CAPTURE(c.label);
            CAPTURE(erase);
            Trashes t;
            const fs::path files = t.sources.home / "files";
            const fs::path info = t.sources.home / "info";
            fs::create_directories(files);
            fs::create_directories(info);
            Trashes::make(files / "photo.jpg", "OLD photo");
            Trashes::make(files / "photo.2.jpg", "NEW photo");
            Trashes::make(files / "photo.jpg.xmp", "NEW edits");
            set_info(t.sources.home, files / "photo.jpg", t.photos / "photo.jpg", c.old_date);
            set_info(t.sources.home, files / "photo.2.jpg", t.photos / "photo.jpg", c.new_date);
            set_info(t.sources.home, files / "photo.jpg.xmp", t.photos / "photo.jpg.xmp",
                     c.xmp_date);

            const TransferResult r = erase ? erase_trashed({(files / "photo.jpg").string()})
                                           : restore({(files / "photo.jpg").string()});
            CHECK(r.errors.empty());
            CHECK(r.files_done == 1);
            CHECK(listing(files) == Names{"photo.2.jpg", "photo.jpg.xmp"});
            if (!erase) {
                CHECK(read_file(t.photos / "photo.jpg") == "OLD photo");
                CHECK_FALSE(fs::exists(t.photos / "photo.jpg.xmp"));
            }
        }
    }

    // Two photos and two .xmp with one .xmp undated and non-matching names: date distance does not
    // decide, so neither .xmp is taken.
    {
        Trashes t;
        const fs::path files = t.sources.home / "files";
        const fs::path info = t.sources.home / "info";
        fs::create_directories(files);
        fs::create_directories(info);
        Trashes::make(files / "p1", "OLD photo");
        Trashes::make(files / "p2", "NEW photo");
        Trashes::make(files / "x1", "edits 1");
        Trashes::make(files / "x2", "edits 2");
        set_info(t.sources.home, files / "p1", t.photos / "photo.jpg", t1);
        set_info(t.sources.home, files / "p2", t.photos / "photo.jpg", t2);
        set_info(t.sources.home, files / "x1", t.photos / "photo.jpg.xmp", t1);
        set_info(t.sources.home, files / "x2", t.photos / "photo.jpg.xmp", "");

        const TransferResult r = erase_trashed({(files / "p1").string()});
        CHECK(r.errors.empty());
        CHECK(r.files_done == 1);
        CHECK(listing(files) == Names{"p2", "x1", "x2"});
    }

    // Two photos and two .xmp with no dates, but matching names in files/: names still resolve it.
    {
        Trashes t;
        const fs::path files = t.sources.home / "files";
        const fs::path info = t.sources.home / "info";
        fs::create_directories(files);
        fs::create_directories(info);
        Trashes::make(files / "photo.jpg", "OLD photo");
        Trashes::make(files / "photo.jpg.xmp", "OLD edits");
        Trashes::make(files / "photo.2.jpg", "NEW photo");
        Trashes::make(files / "photo.2.jpg.xmp", "NEW edits");
        set_info(t.sources.home, files / "photo.jpg", t.photos / "photo.jpg", "");
        set_info(t.sources.home, files / "photo.jpg.xmp", t.photos / "photo.jpg.xmp", "");
        set_info(t.sources.home, files / "photo.2.jpg", t.photos / "photo.jpg", "");
        set_info(t.sources.home, files / "photo.2.jpg.xmp", t.photos / "photo.jpg.xmp", "");

        const TransferResult r = erase_trashed({(files / "photo.jpg").string()});
        CHECK(r.errors.empty());
        CHECK(r.files_done == 2);
        CHECK(listing(files) == Names{"photo.2.jpg", "photo.2.jpg.xmp"});
    }

    // Single photo with no date and one .xmp with no date: still paired as before.
    {
        Trashes t;
        const fs::path files = t.sources.home / "files";
        const fs::path info = t.sources.home / "info";
        fs::create_directories(files);
        fs::create_directories(info);
        Trashes::make(files / "photo.jpg", "only photo");
        Trashes::make(files / "other.xmp", "its edits");
        set_info(t.sources.home, files / "photo.jpg", t.photos / "photo.jpg", "");
        set_info(t.sources.home, files / "other.xmp", t.photos / "photo.jpg.xmp", "");

        const TransferResult r = restore({(files / "photo.jpg").string()});
        CHECK(r.errors.empty());
        CHECK(r.files_done == 2);
        CHECK(read_file(t.photos / "photo.jpg") == "only photo");
        CHECK(read_file(t.photos / "photo.jpg.xmp") == "its edits");
        CHECK(listing(files).empty());
    }

    // Single photo with two .xmp where one lacks a date: date distance cannot decide, both stay.
    {
        Trashes t;
        const fs::path files = t.sources.home / "files";
        const fs::path info = t.sources.home / "info";
        fs::create_directories(files);
        fs::create_directories(info);
        Trashes::make(files / "photo.jpg", "only photo");
        Trashes::make(files / "photo.jpg.xmp", "edits 1");
        Trashes::make(files / "photo.2.jpg.xmp", "edits 2");
        set_info(t.sources.home, files / "photo.jpg", t.photos / "photo.jpg", t1);
        set_info(t.sources.home, files / "photo.jpg.xmp", t.photos / "photo.jpg.xmp", t1);
        set_info(t.sources.home, files / "photo.2.jpg.xmp", t.photos / "photo.jpg.xmp", "");

        const TransferResult r = erase_trashed({(files / "photo.jpg").string()});
        CHECK(r.errors.empty());
        CHECK(r.files_done == 1);
        CHECK(listing(files) == Names{"photo.2.jpg.xmp", "photo.jpg.xmp"});
    }
}

TEST_CASE("trash: non-mount-point subvolume trash is reported, validated and emptied") {
    Trashes t;
    const fs::path disk = t.dir.path / "disk";
    const fs::path subvol = disk / "sub";
    const fs::path work = subvol / "work";
    fs::create_directories(work);
    Trashes::make(work / "a.txt", "nested");
    const fs::path mount_table = t.dir.path / "mountinfo";
    std::ofstream{mount_table} << "1 0 8:1 / " << disk.string() << " rw - btrfs /dev/sda1 rw\n";

    // Trashing into a top that is not a mount point succeeds and reports trash_top.
    const TransferResult trashed = nordend::fs::run_trash({.kind = TransferKind::trash,
                                                           .source = work,
                                                           .names = {"a.txt"},
                                                           .destination = t.sources.home,
                                                           .trash_top = subvol,
                                                           .mount_table = mount_table},
                                                          {}, {});
    CHECK(trashed.refused.empty());
    CHECK(trashed.errors.empty());
    CHECK(trashed.placed == Names{"a.txt"});
    CHECK(trashed.trash_top == subvol);
    const fs::path sub_trash = subvol / std::format(".Trash-{}", ::geteuid());
    CHECK(fs::exists(sub_trash / "files" / "a.txt"));

    // Without extra_tops, mount-only sources miss the subvolume trash.
    TrashSources sources = t.sources;
    sources.tops = nordend::fs::mount_points(
        std::format("1 0 8:1 / {} rw - btrfs /dev/sda1 rw\n", disk.string()));
    CHECK(nordend::fs::existing_trashes(sources).empty());

    // Remembered in extra_tops, it is listed and validated (real dir, owner, no symlinks).
    const fs::path sym_top = t.dir.path / "sym_sub";
    fs::create_directory_symlink(subvol, sym_top);
    const fs::path bad_trash_top = t.dir.path / "bad_trash";
    fs::create_directories(bad_trash_top);
    fs::create_directory_symlink(sub_trash, bad_trash_top / std::format(".Trash-{}", ::geteuid()));
    const fs::path bad_files_top = t.dir.path / "bad_files";
    const fs::path bad_files_trash = bad_files_top / std::format(".Trash-{}", ::geteuid());
    fs::create_directories(bad_files_trash / "info");
    fs::create_directory_symlink(sub_trash / "files", bad_files_trash / "files");

    sources.extra_tops = {t.dir.path / "missing", sym_top, bad_trash_top, bad_files_top, subvol};
    const std::vector<nordend::fs::TrashDir> found = nordend::fs::existing_trashes(sources);
    REQUIRE(found.size() == 1);
    CHECK(found[0].path == sub_trash);
    CHECK(found[0].relative_to == subvol);
    const std::vector<nordend::fs::TrashedItem> listed = nordend::fs::list_trash(sources);
    REQUIRE(listed.size() == 1);
    CHECK(listed[0].name == "a.txt");

    // Wrong owner is rejected.
    TrashSources other_uid = sources;
    other_uid.uid = ::geteuid() + 1;
    CHECK(nordend::fs::existing_trashes(other_uid).empty());

    // Applying state with extra_trashes makes the subvolume trash visible and empty_trash clears
    // it.
    nordend::fs::set_trash_sources(
        {.home = t.sources.home, .tops = *sources.tops, .uid = ::geteuid()});
    EventLoop loop;
    nordend::core::WorkerPool pool{loop, 2};
    nordend::fs::DirectoryWatcher watcher{loop};
    Browser browser{loop,    pool,
                    watcher, nordend::fs::MimeDatabase::load(),
                    [] {},   [](nordend::ui::CursorShape) {}};
    browser.set_home_trash(t.sources.home);
    nordend::views::State state;
    state.extra_trashes = {subvol};
    browser.apply(state);
    CHECK(browser.state().extra_trashes == std::vector<fs::path>{subvol});

    browser.open(nordend::fs::trash_path());
    REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
    REQUIRE(browser.columns().focused_folder()->entries().size() == 1);
    CHECK(browser.columns().focused_folder()->entries()[0].name == "a.txt");

    browser.empty_trash();
    REQUIRE(run_until(loop, [&] {
        return browser.confirm_dialog().is_open() &&
               browser.confirm_dialog().detail() != "Adding up the size…";
    }));
    browser.confirm_dialog().confirm();
    REQUIRE(run_until(loop, [&] {
        return browser.transfers_pending() == 0 && !fs::exists(sub_trash / "files" / "a.txt");
    }));
}

namespace {

// Four files trashed from photos/photo.jpg, the oldest first, in the browser's trash folder. Told
// apart by what is in them.
struct SameNames {
    Trashes t;
    fs::path files = t.sources.home / "files";
    EventLoop loop;
    nordend::core::WorkerPool pool{loop, 2};
    nordend::fs::DirectoryWatcher watcher{loop};
    Browser browser{loop,    pool,
                    watcher, nordend::fs::MimeDatabase::load(),
                    [] {},   [](nordend::ui::CursorShape /*shape*/) {}};
    std::shared_ptr<nordend::views::Folder> folder;

    SameNames() {
        for (const char* number : {"1", "2", "3", "4"}) {
            put(number);
        }
        browser.open(nordend::fs::trash_path());
        browser.set_mode(Browser::Mode::details);
        REQUIRE(settle());
        folder = browser.details().folder();
        REQUIRE(folder->entries().size() == 4);
    }

    // As trashed in minute number.
    void put(const std::string& number) const {
        const std::string name = "photo-" + number + ".jpg";
        Trashes::make(files / name, number);
        Trashes::make(t.sources.home / "info" / (name + ".trashinfo"),
                      std::format("[Trash Info]\nPath={}\nDeletionDate=2026-12-01T10:0{}:00\n",
                                  (t.photos / "photo.jpg").string(), number));
    }

    // Another window or program takes it out.
    void take_out(const std::string& number) const {
        const std::string name = "photo-" + number + ".jpg";
        fs::remove(files / name);
        fs::remove(t.sources.home / "info" / (name + ".trashinfo"));
    }

    bool settle() {
        return run_until(loop, [this] { return !browser.loading(); });
    }

    bool shows(std::size_t count) {
        return run_until(loop, [this, count] { return folder->entries().size() == count; });
    }

    void pick(const std::string& number,
              nordend::views::SelectMode mode = nordend::views::SelectMode::replace) const {
        const auto& entries = folder->entries();
        const auto at = std::ranges::find_if(entries, [&](const nordend::fs::Entry& entry) {
            return read_file(folder->path_of(entry)) == number;
        });
        REQUIRE(at != entries.end());
        folder->set_cursor(static_cast<std::size_t>(at - entries.begin()), mode);
    }

    [[nodiscard]] std::string cursor() const {
        const nordend::fs::Entry* const entry = folder->cursor_entry();
        return entry != nullptr ? read_file(folder->path_of(*entry)) : "";
    }

    [[nodiscard]] Names selected() const {
        Names numbers;
        for (const nordend::fs::Entry& entry : folder->entries()) {
            if (folder->is_selected(entry.name)) {
                numbers.push_back(read_file(folder->path_of(entry)));
            }
        }
        std::ranges::sort(numbers);
        return numbers;
    }

    void press(xkb_keysym_t keysym, nordend::ui::Modifiers modifiers = {}) {
        nordend::ui::KeyEvent event;
        event.keysym = keysym;
        event.modifiers = modifiers;
        browser.key(event, Browser::Clock::now());
    }

    void erase_selected() {
        press(XKB_KEY_Delete, {.shift = true});
        REQUIRE(settle());
        press(XKB_KEY_Return);
        REQUIRE(settle());
    }
};

}  // namespace

TEST_CASE("trash folder: the cursor and the selection stay on their items when numbered anew") {
    using nordend::views::SelectMode;
    SameNames s;
    s.pick("2");
    s.pick("3", SelectMode::toggle);
    s.take_out("1");
    REQUIRE(s.shows(3));
    CHECK(s.cursor() == "3");
    CHECK(s.selected() == Names{"2", "3"});
    s.pick("4", SelectMode::extend);  // from the last one toggled
    CHECK(s.selected() == Names{"3", "4"});

    s.pick("3");
    SUBCASE("deleted for good") {
        s.erase_selected();
        CHECK(listing(s.files) == Names{"photo-2.jpg", "photo-4.jpg"});
    }
    SUBCASE("restored") {
        s.browser.restore();
        REQUIRE(s.settle());
        CHECK(read_file(s.t.photos / "photo.jpg") == "3");
        CHECK(listing(s.files) == Names{"photo-2.jpg", "photo-4.jpg"});
    }
    SUBCASE("after F5") {
        s.take_out("2");
        s.folder->reload();
        CHECK_FALSE(s.folder->entries().empty());
        REQUIRE(s.shows(2));
        CHECK(s.cursor() == "3");
        CHECK(s.selected() == Names{"3"});
    }
}

TEST_CASE("trash folder: an item that goes leaves its selection to none other") {
    SameNames s;
    s.pick("1");
    s.take_out("1");
    REQUIRE(s.shows(3));
    CHECK(s.cursor().empty());
    CHECK(s.selected().empty());
    s.erase_selected();
    CHECK(listing(s.files) == Names{"photo-2.jpg", "photo-3.jpg", "photo-4.jpg"});

    // Its place in files/ taken by a newer one between two readings.
    s.pick("2");
    s.take_out("2");
    Trashes::make(s.files / "photo-2.jpg", "5");
    Trashes::make(s.t.sources.home / "info" / "photo-2.jpg.trashinfo",
                  std::format("[Trash Info]\nPath={}\nDeletionDate=2026-12-01T10:09:00\n",
                              (s.t.photos / "photo.jpg").string()));
    REQUIRE(run_until(s.loop, [&] {
        const auto& entries = s.folder->entries();
        return entries.size() == 3 &&
               std::ranges::any_of(entries, [&](const nordend::fs::Entry& entry) {
                   return s.folder->model().trashed(entry.name)->info.deleted.ends_with("09:00");
               });
    }));
    CHECK(s.selected().empty());
}

TEST_CASE("trash folder: deleting one after another takes the one shown under the cursor") {
    SameNames s;
    s.pick("2");
    s.erase_selected();
    const std::string next = s.cursor();
    REQUIRE_FALSE(next.empty());
    REQUIRE(s.shows(3));
    CHECK(s.cursor() == next);
    s.erase_selected();
    REQUIRE(s.shows(2));
    CHECK_FALSE(fs::exists(s.files / ("photo-" + next + ".jpg")));
    CHECK(fs::exists(s.files / "photo-1.jpg"));
}

TEST_CASE("trash folder: coming back puts the cursor on no other item") {
    SameNames s;
    s.pick("2");
    s.folder.reset();
    s.browser.open(s.t.photos);
    REQUIRE(s.settle());
    s.take_out("1");
    s.browser.back();
    REQUIRE(run_until(s.loop, [&] {
        s.folder = s.browser.details().folder();
        return s.folder && s.folder->is_trash() && s.folder->entries().size() == 3;
    }));
    CHECK((s.cursor().empty() || s.cursor() == "2"));
}

TEST_CASE("trash folder: deleting and restoring several non-contiguous same-name items") {
    using nordend::views::SelectMode;

    SUBCASE("permanent delete removes only the selected same-name items") {
        SameNames s;
        s.pick("4");
        s.pick("2", SelectMode::toggle);
        s.erase_selected();
        REQUIRE(s.shows(2));
        CHECK(listing(s.files) == Names{"photo-1.jpg", "photo-3.jpg"});
        CHECK(read_file(s.files / "photo-1.jpg") == "1");
        CHECK(read_file(s.files / "photo-3.jpg") == "3");
    }

    SUBCASE("restore puts back only selected same-name and hidden items") {
        Trashes t;
        const fs::path files = t.sources.home / "files";
        const fs::path info = t.sources.home / "info";
        const auto put = [&](const std::string& trash_file, const fs::path& original,
                             const std::string& content, const std::string& date) {
            Trashes::make(files / trash_file, content);
            Trashes::make(
                info / (trash_file + ".trashinfo"),
                std::format("[Trash Info]\nPath={}\nDeletionDate={}\n", original.string(), date));
        };
        const fs::path dir1 = t.photos / "one";
        const fs::path dir2 = t.photos / "two";
        const fs::path dir3 = t.photos / "three";
        put("note-1.txt", dir1 / "note.txt", "first", "2026-12-01T10:01:00");
        put("note-2.txt", dir2 / "note.txt", "second", "2026-12-01T10:02:00");
        put("note-3.txt", dir3 / "note.txt", "third", "2026-12-01T10:03:00");
        put(".secret.txt", dir1 / ".secret.txt", "secret", "2026-12-01T10:04:00");

        EventLoop loop;
        nordend::core::WorkerPool pool{loop, 2};
        nordend::fs::DirectoryWatcher watcher{loop};
        Browser browser{loop,    pool,
                        watcher, nordend::fs::MimeDatabase::load(),
                        [] {},   [](nordend::ui::CursorShape /*shape*/) {}};
        browser.set_show_hidden(true);
        browser.open(nordend::fs::trash_path());
        browser.set_mode(Browser::Mode::details);
        REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
        const std::shared_ptr<nordend::views::Folder> folder = browser.details().folder();
        REQUIRE(folder->entries().size() == 4);

        const auto pick_content = [&](const std::string& content, SelectMode mode) {
            const auto& entries = folder->entries();
            const auto it = std::ranges::find_if(entries, [&](const nordend::fs::Entry& entry) {
                return read_file(folder->path_of(entry)) == content;
            });
            REQUIRE(it != entries.end());
            folder->set_cursor(static_cast<std::size_t>(it - entries.begin()), mode);
        };
        pick_content("third", SelectMode::replace);
        pick_content("first", SelectMode::toggle);
        pick_content("secret", SelectMode::toggle);

        browser.restore();
        REQUIRE(run_until(loop, [&] { return folder->entries().size() == 1; }));
        CHECK(read_file(dir1 / "note.txt") == "first");
        CHECK_FALSE(fs::exists(dir2 / "note.txt"));
        CHECK(read_file(dir3 / "note.txt") == "third");
        CHECK(read_file(dir1 / ".secret.txt") == "secret");
        CHECK(listing(files) == Names{"note-2.txt"});
        CHECK(read_file(files / "note-2.txt") == "second");
    }
}
