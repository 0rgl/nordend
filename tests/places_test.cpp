#include "nordend/fs/places.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <fcntl.h>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <iterator>
#include <optional>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>
#include <xkbcommon/xkbcommon-keysyms.h>

#include <doctest/doctest.h>

#include "nordend/core/config.hpp"
#include "nordend/core/event_loop.hpp"
#include "nordend/core/file.hpp"
#include "nordend/core/worker_pool.hpp"
#include "nordend/fs/directory_watcher.hpp"
#include "nordend/fs/mime.hpp"
#include "nordend/fs/trash.hpp"
#include "nordend/ui/icons.hpp"
#include "nordend/ui/text.hpp"
#include "nordend/views/browser.hpp"
#include "nordend/views/folder_tree.hpp"
#include "nordend/views/sidebar.hpp"
#include "temp_dir.hpp"

using nordend::core::EventLoop;
using nordend::fs::Place;
using nordend::fs::PlaceSources;
using nordend::fs::UserDir;
using nordend::test::TempDir;
using nordend::views::Browser;
using nordend::views::place_holding;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

namespace {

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

std::vector<std::string> labels(const std::vector<Place>& places) {
    std::vector<std::string> out;
    out.reserve(places.size());
    for (const Place& place : places) {
        out.push_back(place.label);
    }
    return out;
}

nordend::ui::KeyEvent key(xkb_keysym_t keysym, bool ctrl = false) {
    nordend::ui::KeyEvent event;
    event.keysym = keysym;
    event.modifiers.ctrl = ctrl;
    return event;
}

// A home with Pictures and Downloads, a config dir, an empty mount table.
struct Home {
    TempDir dir;
    PlaceSources sources{.home = dir.path / "home",
                         .config_home = dir.path / "home" / ".config",
                         .mountinfo = dir.path / "mountinfo"};

    Home() {
        fs::create_directories(sources.home / "Pictures");
        fs::create_directories(sources.home / "Downloads");
        fs::create_directories(sources.config_home);
        std::ofstream{sources.mountinfo} << "";
    }
};

}  // namespace

TEST_CASE("places: user-dirs.dirs") {
    const fs::path home{"/home/me"};
    const std::vector<UserDir> dirs = nordend::fs::parse_user_dirs(
        "# written by xdg-user-dirs-update\n"
        "XDG_DESKTOP_DIR=\"$HOME/Scrivania\"\n"
        "XDG_DOWNLOAD_DIR=\"$HOME/Scaricati\"\n"
        "XDG_TEMPLATES_DIR=\"$HOME/\"\n"
        "XDG_PICTURES_DIR=\"/data/photos\"\n"
        "XDG_MUSIC_DIR=\"relative/not/allowed\"\n"
        "  XDG_VIDEOS_DIR = \"$HOME/Video\"  \n"
        "garbage\n",
        home);
    CHECK(dirs == std::vector<UserDir>{{.key = "DESKTOP", .path = "/home/me/Scrivania"},
                                       {.key = "DOWNLOAD", .path = "/home/me/Scaricati"},
                                       {.key = "PICTURES", .path = "/data/photos"},
                                       {.key = "VIDEOS", .path = "/home/me/Video"}});
}

TEST_CASE("places: GTK bookmarks") {
    const std::vector<Place> places = nordend::fs::parse_bookmarks(
        "file:///run/media/me/DATA/fotografia Photos\n"
        "file:///tmp/with%20space\n"
        "sftp://host/home/me Remote\n"
        "file:///bad%zzescape\n"
        "\n");
    REQUIRE(places.size() == 3);
    CHECK(places[0].label == "Photos");
    CHECK(places[0].path == "/run/media/me/DATA/fotografia");
    CHECK(places[0].section == Place::Section::bookmarks);
    CHECK(places[1].label == "with space");
    CHECK(places[1].path == "/tmp/with space");
    CHECK(places[2].path == "/bad%zzescape");
}

TEST_CASE("bookmarks: added at the end as GLib writes them, removed, the rest kept") {
    const std::string text =
        "sftp://host/home/me Remote\n"
        "file:///run/media/me/DATA/fotografia Photos\n"
        "file:///tmp/with%20space";  // no newline at the end
    const std::optional<std::string> added =
        nordend::fs::add_bookmark(text, "/home/me/Viaggi/naïve 2026/");
    REQUIRE(added);
    CHECK(added.value_or("") == text + "\nfile:///home/me/Viaggi/na%C3%AFve%202026\n");
    // Already there, with or without the slash, as written or decoded.
    CHECK_FALSE(nordend::fs::add_bookmark(text, "/tmp/with space"));
    CHECK_FALSE(nordend::fs::add_bookmark(text, "/run/media/me/DATA/fotografia/"));
    CHECK(nordend::fs::parse_bookmarks(added.value_or("")).back().path ==
          "/home/me/Viaggi/naïve 2026");

    const std::optional<std::string> removed =
        nordend::fs::remove_bookmark(added.value_or(""), "/run/media/me/DATA/fotografia");
    CHECK(removed.value_or("") ==
          "sftp://host/home/me Remote\n"
          "file:///tmp/with%20space\n"
          "file:///home/me/Viaggi/na%C3%AFve%202026\n");
    CHECK_FALSE(nordend::fs::remove_bookmark(text, "/elsewhere"));
    CHECK(nordend::fs::add_bookmark("", "/a") == std::optional<std::string>{"file:///a\n"});
}

TEST_CASE("bookmarks: renamed, the URI as written and the other lines kept") {
    const std::string text =
        "sftp://host/home/me Remote\n"
        "file:///run/media/me/DATA/fotografia Photos\n"
        "file:///tmp/with%20space";  // no newline at the end
    CHECK(nordend::fs::rename_bookmark(text, "/tmp/with space/", "  Two words, naïve ") ==
          std::optional<std::string>{"sftp://host/home/me Remote\n"
                                     "file:///run/media/me/DATA/fotografia Photos\n"
                                     "file:///tmp/with%20space Two words, naïve"});
    // Empty, or the folder's own name: no label, the sidebar shows the name.
    const std::string plain =
        "sftp://host/home/me Remote\n"
        "file:///run/media/me/DATA/fotografia\n"
        "file:///tmp/with%20space";
    CHECK(nordend::fs::rename_bookmark(text, "/run/media/me/DATA/fotografia", "") ==
          std::optional<std::string>{plain});
    CHECK(nordend::fs::rename_bookmark(text, "/run/media/me/DATA/fotografia", "fotografia") ==
          std::optional<std::string>{plain});
    // One line, whatever was typed.
    CHECK(nordend::fs::rename_bookmark("file:///a\n", "/a", "x\ny\tz") ==
          std::optional<std::string>{"file:///a x y z\n"});
    CHECK(nordend::fs::parse_bookmarks(
              nordend::fs::rename_bookmark(text, "/tmp/with space", "Spaced").value_or(""))
              .back()
              .label == "Spaced");
    CHECK_FALSE(nordend::fs::rename_bookmark(text, "/elsewhere", "x"));
}

TEST_CASE("bookmarks: pointed elsewhere, keeping the label and the place") {
    const std::string text = "file:///a Alpha\nfile:///b\nfile:///c\n";
    CHECK(nordend::fs::repoint_bookmark(text, "/a", "/home/me/naïve 2026/") ==
          std::optional<std::string>{
              "file:///home/me/na%C3%AFve%202026 Alpha\nfile:///b\nfile:///c\n"});
    CHECK(nordend::fs::repoint_bookmark(text, "/b/", "/z") ==
          std::optional<std::string>{"file:///a Alpha\nfile:///z\nfile:///c\n"});
    CHECK_FALSE(nordend::fs::repoint_bookmark(text, "/elsewhere", "/z"));
}

TEST_CASE("bookmarks: moved among the shown ones, the others staying put") {
    const std::string text =
        "file:///a\n"
        "sftp://host/x Remote\n"
        "file:///b Bee\n"
        "\n"
        "file:///c";
    CHECK(nordend::fs::move_bookmark(text, "/b", -1) ==
          std::optional<std::string>{"file:///b Bee\n"
                                     "sftp://host/x Remote\n"
                                     "file:///a\n"
                                     "\n"
                                     "file:///c"});
    CHECK(nordend::fs::move_bookmark(text, "/b", 1) ==
          std::optional<std::string>{"file:///a\n"
                                     "sftp://host/x Remote\n"
                                     "file:///c\n"
                                     "\n"
                                     "file:///b Bee"});
    CHECK_FALSE(nordend::fs::move_bookmark(text, "/a", -1));  // first already
    CHECK_FALSE(nordend::fs::move_bookmark(text, "/c", 1));   // last already
    CHECK_FALSE(nordend::fs::move_bookmark(text, "/elsewhere", 1));
    CHECK_FALSE(nordend::fs::move_bookmark(text, "/a", 0));
}

TEST_CASE("bookmarks: written all at once, the folder made, the permissions kept") {
    const TempDir dir;
    const std::filesystem::path file = dir.path / "config" / "gtk-3.0" / "bookmarks";
    CHECK_FALSE(nordend::core::write_file_atomically(file, "file:///a\n"));
    CHECK(nordend::core::read_text_file(file).text == "file:///a\n");
    CHECK((std::filesystem::status(file).permissions() & std::filesystem::perms::all) ==
          (std::filesystem::perms::owner_read | std::filesystem::perms::owner_write |
           std::filesystem::perms::group_read | std::filesystem::perms::others_read));
    std::filesystem::permissions(
        file, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write);
    CHECK_FALSE(nordend::core::write_file_atomically(file, "file:///b\n"));
    CHECK(nordend::core::read_text_file(file).text == "file:///b\n");
    CHECK((std::filesystem::status(file).permissions() & std::filesystem::perms::all) ==
          (std::filesystem::perms::owner_read | std::filesystem::perms::owner_write));
    // Nothing left beside it.
    std::size_t files = 0;
    for ([[maybe_unused]] const auto& entry :
         std::filesystem::directory_iterator{file.parent_path()}) {
        ++files;
    }
    CHECK(files == 1);
    // A folder where the file should be: an error, nothing else.
    CHECK(nordend::core::write_file_atomically(dir.path / "config", "x"));
    // The folders made are rwx------, as the XDG base directory spec asks.
    for (const std::filesystem::path& folder : {dir.path / "config", file.parent_path()}) {
        CHECK((std::filesystem::status(folder).permissions() & std::filesystem::perms::all) ==
              std::filesystem::perms::owner_all);
    }
    // A new file gets the mode asked for; one already there keeps its own.
    using std::filesystem::perms;
    const auto mode_of = [](const std::filesystem::path& path) {
        return std::filesystem::status(path).permissions() & perms::all;
    };
    const std::filesystem::path own = dir.path / "state" / "nordend" / "state.toml";
    CHECK_FALSE(nordend::core::write_file_atomically(
        own, "a", {.mode = 0600, .private_file = false, .through_links = true}));
    CHECK(mode_of(own) == (perms::owner_read | perms::owner_write));
    std::filesystem::permissions(file, perms::owner_read | perms::owner_write | perms::group_read);
    CHECK_FALSE(nordend::core::write_file_atomically(
        file, "file:///c\n", {.mode = 0600, .private_file = false, .through_links = true}));
    CHECK(mode_of(file) == (perms::owner_read | perms::owner_write | perms::group_read));
    // The program's own file, left readable by an older version: its mode and its folder's are
    // put right.
    std::filesystem::permissions(
        own, perms::owner_read | perms::owner_write | perms::group_read | perms::others_read);
    std::filesystem::permissions(own.parent_path(), perms::owner_all | perms::group_read |
                                                        perms::group_exec | perms::others_read |
                                                        perms::others_exec);
    CHECK_FALSE(nordend::core::write_file_atomically(
        own, "b", {.mode = 0600, .private_file = true, .through_links = true}));
    CHECK(mode_of(own) == (perms::owner_read | perms::owner_write));
    CHECK(mode_of(own.parent_path()) == perms::owner_all);
}

TEST_CASE("bookmarks: written through a symbolic link, the link stays") {
    const TempDir dir;
    // A dotfiles repository's file, linked into place (GNU Stow, home-manager).
    const std::filesystem::path kept = dir.path / "dotfiles" / "bookmarks";
    std::filesystem::create_directories(kept.parent_path());
    std::ofstream{kept} << "file:///a\n";
    std::filesystem::permissions(kept, std::filesystem::perms::owner_read |
                                           std::filesystem::perms::owner_write |
                                           std::filesystem::perms::group_read);
    const std::filesystem::path link = dir.path / "config" / "bookmarks";
    std::filesystem::create_directories(link.parent_path());
    std::filesystem::create_symlink("../dotfiles/bookmarks", link);
    CHECK_FALSE(nordend::core::write_file_atomically(link, "file:///b\n"));
    CHECK(std::filesystem::is_symlink(link));
    CHECK(nordend::core::read_text_file(kept).text == "file:///b\n");
    CHECK((std::filesystem::status(kept).permissions() & std::filesystem::perms::all) ==
          (std::filesystem::perms::owner_read | std::filesystem::perms::owner_write |
           std::filesystem::perms::group_read));
    // The link was put back, so that what watches its folder hears of the change.
    struct stat before{};
    REQUIRE(::lstat(link.c_str(), &before) == 0);
    CHECK_FALSE(nordend::core::write_file_atomically(link, "file:///c\n"));
    struct stat after{};
    REQUIRE(::lstat(link.c_str(), &after) == 0);
    CHECK(S_ISLNK(after.st_mode));
    CHECK(after.st_ino != before.st_ino);
    CHECK(std::filesystem::read_symlink(link) == "../dotfiles/bookmarks");
    // Nothing left beside the target, nor beside the link.
    for (const std::filesystem::path& folder : {kept.parent_path(), link.parent_path()}) {
        CHECK(std::distance(std::filesystem::directory_iterator{folder},
                            std::filesystem::directory_iterator{}) == 1);
    }
    // A link that leads nowhere: an error, and the link is left as it was.
    const std::filesystem::path dangling = dir.path / "config" / "nowhere";
    std::filesystem::create_symlink("../dotfiles/missing", dangling);
    CHECK(nordend::core::write_file_atomically(dangling, "x"));
    CHECK(std::filesystem::is_symlink(dangling));
    CHECK_FALSE(std::filesystem::exists(dir.path / "dotfiles" / "missing"));
    // Not through links (the app's icon): the link is replaced, what it leads to left alone.
    CHECK_FALSE(nordend::core::write_file_atomically(
        link, "icon", {.mode = 0644, .private_file = false, .through_links = false}));
    CHECK_FALSE(std::filesystem::is_symlink(link));
    CHECK(nordend::core::read_text_file(link).text == "icon");
    CHECK(nordend::core::read_text_file(kept).text == "file:///c\n");
}

TEST_CASE("places: mounts") {
    const std::vector<Place> places = nordend::fs::parse_mounts(
        "22 1 0:21 / / rw,relatime - btrfs /dev/nvme0n1p2 rw\n"
        "38 27 8:0 / /run/media/me/DATA rw,noatime - ext4 /dev/sda rw\n"
        "39 27 8:17 / /run/media/me/MY\\040STICK rw - vfat /dev/sdb1 rw\n"
        "40 27 8:18 / /mnt/backup rw - ext4 /dev/sdc1 rw\n"
        "41 27 8:18 / /mnt/backup rw - ext4 /dev/sdc1 rw\n"
        "42 27 0:5 / /media rw - tmpfs tmpfs rw\n"
        "43 27 0:6 / /home/me/mnt/x rw - tmpfs tmpfs rw\n"
        "short line\n");
    CHECK(labels(places) == std::vector<std::string>{"DATA", "MY STICK", "backup"});
    CHECK(places[1].path == "/run/media/me/MY STICK");
    CHECK(places[0].section == Place::Section::drives);
}

TEST_CASE("places: bind mounts skipped, btrfs subvol kept, x-gvfs hints honored") {
    CHECK_FALSE(nordend::fs::is_bind_mount("/", "rw"));
    CHECK(nordend::fs::is_bind_mount("/sub/dir", "rw"));
    CHECK_FALSE(nordend::fs::is_bind_mount("/@data", "rw,subvol=/@data"));
    CHECK(nordend::fs::is_bind_mount("/@data/nested", "rw,subvol=/@data"));

    const std::string mountinfo =
        "22 1 0:21 / / rw - btrfs /dev/nvme0n1p2 rw,subvol=/@\n"
        "38 27 8:0 /@data /mnt/data rw - btrfs /dev/sda1 rw,subvol=/@data\n"
        "39 27 8:0 /sub/bind /mnt/bound rw - ext4 /dev/sda1 rw\n"
        "40 27 8:1 / /mnt/hidden rw - ext4 /dev/sdb1 rw\n"
        "41 27 8:2 / /srv/photos rw - ext4 /dev/sdc1 rw\n"
        "42 27 8:3 / /mnt/plain rw - ext4 /dev/sdd1 rw\n";
    const std::string fstab =
        "# comment\n"
        "/dev/sdb1 /mnt/hidden ext4 defaults,x-gvfs-hide 0 2\n"
        "/dev/sdc1 /srv/photos ext4 defaults,x-gvfs-show,x-gvfs-name=My%20Photos 0 2\n"
        "/dev/sdd1 /mnt/plain ext4 defaults,x-gvfs-name=Archive 0 2\n";
    const std::vector<Place> places = nordend::fs::parse_mounts(mountinfo, fstab);
    CHECK(labels(places) == std::vector<std::string>{"data", "My Photos", "Archive"});
    CHECK(places[1].path == "/srv/photos");
    CHECK(places[2].path == "/mnt/plain");
}

TEST_CASE("places: load, without user-dirs.dirs") {
    Home home;
    fs::create_directories(home.sources.config_home / "gtk-3.0");
    std::ofstream{home.sources.config_home / "gtk-3.0" / "bookmarks"} << "file:///srv Served\n";
    std::ofstream{home.sources.mountinfo}
        << "38 27 8:0 / /run/media/me/DATA rw - ext4 /dev/sda rw\n";
    const std::vector<Place> places = nordend::fs::load_places(home.sources);
    // The usual names that exist, in the sidebar's order; the file system first in Drives.
    CHECK(labels(places) == std::vector<std::string>{"Home", "Downloads", "Pictures", "Trash",
                                                     "Served", "File system", "DATA"});
    CHECK(places[0].path == home.sources.home);
    CHECK(places[3].path == nordend::fs::trash_path());
    CHECK(places[5].path == "/");
    CHECK(places[5].section == Place::Section::drives);
    CHECK(places[5].key == "filesystem");
    CHECK(places[6].section == Place::Section::drives);
}

TEST_CASE("places: load, with user-dirs.dirs") {
    Home home;
    fs::create_directories(home.sources.home / "Immagini");
    std::ofstream{home.sources.config_home / "user-dirs.dirs"}
        << "XDG_PICTURES_DIR=\"$HOME/Immagini\"\nXDG_MUSIC_DIR=\"$HOME/Musica\"\n";
    // Downloads exists but the file does not name it; Musica is named but missing.
    CHECK(labels(nordend::fs::load_places(home.sources)) ==
          std::vector<std::string>{"Home", "Immagini", "Trash", "File system"});
}

TEST_CASE("places: each place has its name for [sidebar], whatever its folder is called") {
    Home home;
    for (const char* name : {"Desktop", "Documents", "Music", "Videos"}) {
        fs::create_directories(home.sources.home / name);
    }
    std::vector<std::string> keys;
    for (const Place& place : nordend::fs::load_places(home.sources)) {
        keys.push_back(place.key);
    }
    // Every name config.toml takes, and only those.
    CHECK(keys == std::vector<std::string>(nordend::core::kPlaceNames.begin(),
                                           nordend::core::kPlaceNames.end()));

    fs::create_directories(home.sources.home / "Pobrane");
    std::ofstream{home.sources.config_home / "user-dirs.dirs"}
        << "XDG_DOWNLOAD_DIR=\"$HOME/Pobrane\"\n";
    std::ofstream{home.sources.mountinfo} << "38 27 8:0 / /mnt/data rw - ext4 /dev/sda rw\n";
    const std::vector<Place> places = nordend::fs::load_places(home.sources);
    REQUIRE(places.size() == 5);
    CHECK(places[1].label == "Pobrane");
    CHECK(places[1].key == "downloads");
    CHECK(places[4].path == "/mnt/data");
    CHECK(places[4].key.empty());  // a mount goes by its UUID or mount point
}

TEST_CASE("places: [sidebar]'s order first, its hidden ones left out, sections kept whole") {
    const auto place = [](std::string label, std::string key) {
        return Place{.section = Place::Section::places,
                     .label = label,
                     .path = "/home/me/" + label,
                     .icon = "folder",
                     .disk = {},
                     .key = std::move(key)};
    };
    const auto device = [](std::string label, std::string path, std::string uuid) {
        return Place{.section = Place::Section::drives,
                     .label = std::move(label),
                     .path = std::move(path),
                     .icon = "database",
                     .disk = {.volume = {},
                              .mounted = true,
                              .ejectable = false,
                              .image = false,
                              .uuid = std::move(uuid)}};
    };
    const std::vector<Place> places{
        place("Home", "home"),
        place("Downloads", "downloads"),
        place("Music", "music"),
        place("Trash", "trash"),
        {.section = Place::Section::bookmarks,
         .label = "work",
         .path = "/srv/work",
         .icon = "folder"},
        {.section = Place::Section::bookmarks,
         .label = "notes",
         .path = "/srv/notes",
         .icon = "folder"},
        {.section = Place::Section::drives,
         .label = "File system",
         .path = "/",
         .icon = "server",
         .disk = {},
         .key = "filesystem"},
        device("data", "/mnt/data", "aaaa-1111"),
        device("backup", "/mnt/backup", ""),
        device("pen", "", "bbbb-2222"),  // not mounted
        device("root a", "/mnt/a", "cccc"),
        device("root b", "/mnt/b", "cccc"),  // the same file system, mounted twice
    };
    CHECK(nordend::fs::arrange_places(places, {}) == places);

    const std::vector<Place> arranged = nordend::fs::arrange_places(
        places, {.places_order = {"trash", "music", "trash"},
                 .places_hidden = {"downloads"},
                 // A UUID in any case, a mount point with its end slash or not.
                 .drives_order = {"BBBB-2222", "/mnt/backup/", "/mnt/data", "filesystem"},
                 // data is hidden by its UUID, but put first by its mount point: it stays.
                 .drives_hidden = {"CCCC", "aaaa-1111"}});
    CHECK(labels(arranged) == std::vector<std::string>{"Trash", "Music", "Home", "work", "notes",
                                                       "pen", "backup", "data", "File system"});

    // The file system goes by its name in Drives, in any case, or by its mount point.
    CHECK(labels(nordend::fs::arrange_places(places, {.drives_hidden = {"filesystem"}})) ==
          std::vector<std::string>{"Home", "Downloads", "Music", "Trash", "work", "notes", "data",
                                   "backup", "pen", "root a", "root b"});
    // By its mount point too, as the other drives.
    CHECK(labels(nordend::fs::arrange_places(places, {.drives_hidden = {"/"}})).size() ==
          places.size() - 1);
    CHECK(labels(nordend::fs::arrange_places(places, {.drives_order = {"FileSystem"}}))[6] ==
          "File system");
}

TEST_CASE("places: \"filesystem\" from places_order and places_hidden goes to Drives") {
    using nordend::fs::SidebarRules;
    using nordend::fs::with_filesystem_in_drives;
    // Hidden among the places before 0.14.2: hidden among the drives; its place in the order is
    // dropped, the file system being first in Drives.
    const SidebarRules hidden{.places_order = {"home"},
                              .places_hidden = {"music", "filesystem"},
                              .drives_order = {"/mnt/data"},
                              .drives_hidden = {"/mnt/backup"}};
    const SidebarRules moved{.places_order = {"home"},
                             .places_hidden = {"music"},
                             .drives_order = {"/mnt/data"},
                             .drives_hidden = {"/mnt/backup", "filesystem"}};
    CHECK(with_filesystem_in_drives(hidden, true) == moved);
    CHECK(with_filesystem_in_drives(hidden, false) == moved);
    CHECK(with_filesystem_in_drives({.places_order = {"filesystem", "trash"}}, true) ==
          SidebarRules{.places_order = {"trash"}});
    // In both lists: config.toml showed it, and still does; the sidebar's menu hid it, and still
    // does (Hide from Sidebar leaves a name in the order).
    const SidebarRules both{.places_order = {"filesystem"}, .places_hidden = {"filesystem"}};
    CHECK(with_filesystem_in_drives(both, true) == SidebarRules{});
    CHECK(with_filesystem_in_drives(both, false) == SidebarRules{.drives_hidden = {"filesystem"}});
    // Once only, and rules without it stay as they are.
    CHECK(with_filesystem_in_drives(
              {.places_hidden = {"filesystem"}, .drives_hidden = {"filesystem"}}, true) ==
          SidebarRules{.drives_hidden = {"filesystem"}});
    const SidebarRules plain{.places_order = {"trash"}, .drives_hidden = {"/mnt/backup"}};
    CHECK(with_filesystem_in_drives(plain, true) == plain);
}

TEST_CASE("places: --check-config says what [sidebar] names that is not there now") {
    Home home;  // Pictures and Downloads
    std::ofstream{home.sources.mountinfo} << "38 27 8:0 / /mnt/data rw - ext4 /dev/sda rw\n";
    const fs::path uuids = home.dir.path / "by-uuid";
    fs::create_directories(uuids);
    std::ofstream{uuids / "AAAA-1111"} << "";
    const nordend::fs::SidebarRules rules{
        .places_order = {"pictures", "desktop"},
        .places_hidden = {"music", "filesystem"},
        .drives_order = {"/mnt/data/", "/data", "aaaa-1111", "filesystem", "/"},
        .drives_hidden = {"/mnt/gone", "dead-beef"}};
    CHECK(nordend::fs::sidebar_rule_notes(rules, home.sources, uuids) ==
          std::vector<std::string>{
              "sidebar.places_order: 'desktop' is not a folder here",
              "sidebar.places_hidden: 'music' is not a folder here",
              "sidebar.places_hidden: 'filesystem' is in Drives since 0.14.2: name it in "
              "sidebar.drives_hidden",
              "sidebar.drives_order: '/data' is not under /run/media, /media or /mnt, where the "
              "sidebar lists mounts",
              "sidebar.drives_hidden: '/mnt/gone' is not mounted now",
              "sidebar.drives_hidden: 'dead-beef' is the UUID of no disk here now"});
    CHECK(nordend::fs::sidebar_rule_notes({}, home.sources, uuids).empty());
}

TEST_CASE("places: the watcher follows the bookmarks off the loop thread") {
    Home home;
    fs::create_directories(home.sources.config_home / "gtk-3.0");
    EventLoop loop;
    nordend::core::WorkerPool pool{loop, 2};
    int changes = 0;
    nordend::fs::PlacesWatcher watcher{loop, pool, home.sources, [&] { ++changes; }};
    // Initial load runs asynchronously on the worker pool, never synchronously in the constructor.
    CHECK(watcher.places().empty());
    REQUIRE(run_until(loop, [&] { return changes > 0; }));
    CHECK(watcher.places().size() == 5);
    const int before = changes;
    std::ofstream{home.sources.config_home / "gtk-3.0" / "bookmarks"} << "file:///srv\n";
    CHECK(run_until(loop, [&] { return changes > before; }));
    const std::vector<std::string> shown = labels(watcher.places());
    REQUIRE(shown.size() == 6);
    CHECK(shown[4] == "srv");
    CHECK(shown[5] == "File system");
}

TEST_CASE("places: explicit user dir on a remote mount is kept without stat") {
    Home home;
    std::ofstream{home.sources.mountinfo} << "22 1 0:21 / / rw - ext4 /dev/sda1 rw\n"
                                          << "30 22 0:30 / /mnt/nas rw - nfs4 server:/share rw\n";
    std::ofstream{home.sources.config_home / "user-dirs.dirs"}
        << "XDG_PICTURES_DIR=\"/mnt/nas/Pictures\"\n"
           "XDG_MUSIC_DIR=\"$HOME/NoSuchLocalMusic\"\n";
    const std::vector<Place> places = nordend::fs::load_places(home.sources);
    const std::vector<std::string> names = labels(places);
    CHECK(std::ranges::contains(names, "Pictures"));
    CHECK_FALSE(std::ranges::contains(names, "NoSuchLocalMusic"));
}

TEST_CASE("places: icons exist in the icon font") {
    nordend::ui::FontSystem fonts;
    nordend::ui::IconSet icons{fonts};
    REQUIRE(icons.available());
    Home home;
    std::ofstream{home.sources.mountinfo} << "38 27 8:0 / /mnt/x rw - ext4 /dev/sda rw\n";
    std::ofstream{home.sources.config_home / "user-dirs.dirs"}
        << "XDG_DESKTOP_DIR=\"$HOME/a\"\nXDG_DOCUMENTS_DIR=\"$HOME/b\"\n"
           "XDG_DOWNLOAD_DIR=\"$HOME/c\"\nXDG_MUSIC_DIR=\"$HOME/d\"\n"
           "XDG_PICTURES_DIR=\"$HOME/e\"\nXDG_VIDEOS_DIR=\"$HOME/f\"\n";
    for (const char* name : {"a", "b", "c", "d", "e", "f"}) {
        fs::create_directories(home.sources.home / name);
    }
    fs::create_directories(home.sources.config_home / "gtk-3.0");
    std::ofstream{home.sources.config_home / "gtk-3.0" / "bookmarks"} << "file:///srv\n";
    const std::vector<Place> places = nordend::fs::load_places(home.sources);
    CHECK(places.size() == 11);
    for (const Place& place : places) {
        CHECK_MESSAGE(icons.has(place.icon), place.icon);
    }
    CHECK(icons.has("trash-filled"));  // the trash's when it is not empty
}

TEST_CASE("places: the place holding a folder") {
    const std::vector<Place> places{
        {.label = "Home", .path = "/home/me", .icon = "folder"},
        {.label = "Pictures", .path = "/home/me/Pictures", .icon = "folder"},
        {.label = "File system", .path = "/", .icon = "folder"},
        {.label = "Pic", .path = "/home/me/Pic", .icon = "folder"},
    };
    CHECK(place_holding(places, "/home/me/Pictures/2026") == 1U);
    CHECK(place_holding(places, "/home/me/Pictures/") == 1U);
    CHECK(place_holding(places, "/home/me/Pictures2") == 0U);  // whole names only
    CHECK(place_holding(places, "/home/me") == 0U);
    CHECK(place_holding(places, "/etc") == 2U);
    CHECK_FALSE(place_holding(std::vector<Place>{places[1]}, "/etc").has_value());
}

TEST_CASE("places: the sidebar follows [sidebar] as it changes; the places stay whole") {
    EventLoop loop;
    nordend::core::WorkerPool pool{loop, 2};
    nordend::fs::DirectoryWatcher watcher{loop};
    Browser browser{loop,    pool,
                    watcher, nordend::fs::MimeDatabase::load(),
                    [] {},   [](nordend::ui::CursorShape /*shape*/) {}};
    browser.set_places(
        {{.label = "Home", .path = "/home/me", .icon = "home", .key = "home"},
         {.label = "Music", .path = "/home/me/Music", .icon = "music", .key = "music"},
         {.label = "File system", .path = "/", .icon = "server", .key = "filesystem"}});
    browser.set_sidebar_rules({.places_order = {"filesystem"}, .places_hidden = {"music"}});
    CHECK(labels(browser.sidebar().places()) == std::vector<std::string>{"File system", "Home"});
    browser.set_sidebar_rules({});
    CHECK(labels(browser.sidebar().places()) ==
          std::vector<std::string>{"Home", "Music", "File system"});
}

TEST_CASE("places: the sidebar opens a place from the keyboard") {
    TempDir dir;
    fs::create_directories(dir.path / "a" / "inner");
    fs::create_directories(dir.path / "b");
    EventLoop loop;
    nordend::core::WorkerPool pool{loop, 2};
    nordend::fs::DirectoryWatcher watcher{loop};
    Browser browser{loop,    pool,
                    watcher, nordend::fs::MimeDatabase::load(),
                    [] {},   [](nordend::ui::CursorShape /*shape*/) {}};
    browser.set_places({{.label = "a", .path = dir.path / "a", .icon = "folder"},
                        {.label = "b", .path = dir.path / "b", .icon = "folder"}});
    browser.open(dir.path / "a");
    browser.set_mode(Browser::Mode::grid);
    REQUIRE(run_until(loop, [&] { return !browser.loading(); }));

    const auto now = Browser::Clock::now();
    browser.key(key(XKB_KEY_F6), now);
    CHECK(browser.sidebar().focused());
    // Without a draw the sidebar does not know the current place yet: it starts on the first.
    CHECK(browser.sidebar().cursor() == 0U);
    browser.key(key(XKB_KEY_Down), now);
    CHECK(browser.sidebar().cursor() == 1U);
    CHECK_FALSE(browser.grid().folder()->cursor().has_value());  // the view did not move
    browser.key(key(XKB_KEY_Return), now);
    CHECK_FALSE(browser.sidebar().focused());
    CHECK(browser.mode() == Browser::Mode::grid);
    CHECK(browser.grid().folder()->path() == dir.path / "b");

    browser.key(key(XKB_KEY_F6), now);
    browser.key(key(XKB_KEY_Escape), now);
    CHECK_FALSE(browser.sidebar().focused());
    CHECK(browser.grid().folder()->path() == dir.path / "b");

    // Ctrl+B hides it and takes the keyboard back; F6 shows it again.
    browser.key(key(XKB_KEY_F6), now);
    browser.key(key(XKB_KEY_b, true), now);
    CHECK_FALSE(browser.sidebar_visible());
    CHECK_FALSE(browser.sidebar().focused());
    browser.key(key(XKB_KEY_F6), now);
    CHECK(browser.sidebar_visible());
    CHECK(browser.sidebar().focused());
}

TEST_CASE("places: the sidebar's tree from the keyboard") {
    TempDir dir;
    fs::create_directories(dir.path / "a" / "inner" / "deep");
    fs::create_directories(dir.path / "b");
    EventLoop loop;
    nordend::core::WorkerPool pool{loop, 2};
    nordend::fs::DirectoryWatcher watcher{loop};
    Browser browser{loop,    pool,
                    watcher, nordend::fs::MimeDatabase::load(),
                    [] {},   [](nordend::ui::CursorShape /*shape*/) {}};
    browser.set_places({{.section = Place::Section::bookmarks,
                         .label = "a",
                         .path = dir.path / "a",
                         .icon = "folder",
                         .disk = {}},
                        {.section = Place::Section::bookmarks,
                         .label = "b",
                         .path = dir.path / "b",
                         .icon = "folder",
                         .disk = {}}});
    browser.open(dir.path / "b");
    browser.set_mode(Browser::Mode::grid);
    REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
    const auto now = Browser::Clock::now();
    auto& sidebar = browser.sidebar();

    // Without the tree Left and Right are the sidebar's, and do nothing.
    browser.key(key(XKB_KEY_F6), now);
    CHECK(browser.key(key(XKB_KEY_Right), now));
    CHECK(browser.key(key(XKB_KEY_Left), now));
    CHECK(sidebar.cursor() == 0U);
    CHECK(sidebar.cursor_folder().empty());

    browser.set_sidebar_tree(true);
    REQUIRE(sidebar.tree() != nullptr);
    const auto settled = [&] { return run_until(loop, [&] { return !sidebar.tree()->busy(); }); };
    browser.key(key(XKB_KEY_Right), now);  // unfolds a
    REQUIRE(settled());
    CHECK(sidebar.cursor_folder().empty());
    browser.key(key(XKB_KEY_Right), now);  // into it
    CHECK(sidebar.cursor() == 0U);
    CHECK(sidebar.cursor_folder() == dir.path / "a" / "inner");
    browser.key(key(XKB_KEY_Down), now);
    CHECK(sidebar.cursor() == 1U);
    CHECK(sidebar.cursor_folder().empty());
    browser.key(key(XKB_KEY_Up), now);
    browser.key(key(XKB_KEY_Right), now);  // unfolds inner
    REQUIRE(settled());
    browser.key(key(XKB_KEY_Right), now);
    CHECK(sidebar.cursor_folder() == dir.path / "a" / "inner" / "deep");
    browser.key(key(XKB_KEY_Left), now);  // deep is folded: up to inner
    CHECK(sidebar.cursor_folder() == dir.path / "a" / "inner");
    browser.key(key(XKB_KEY_Left), now);  // folds inner
    CHECK(sidebar.cursor_folder() == dir.path / "a" / "inner");
    CHECK(sidebar.tree()->fold_of(dir.path / "a", dir.path / "a" / "inner", false) ==
          nordend::views::FolderTree::Fold::folded);
    browser.key(key(XKB_KEY_Left), now);  // up to the place
    CHECK(sidebar.cursor() == 0U);
    CHECK(sidebar.cursor_folder().empty());

    // F2 and Alt+Down are the bookmarks', not the folders' in their tree.
    browser.key(key(XKB_KEY_Right), now);
    REQUIRE(sidebar.cursor_folder() == dir.path / "a" / "inner");
    browser.key(key(XKB_KEY_F2), now);
    CHECK_FALSE(sidebar.renaming());
    nordend::ui::KeyEvent alt_down = key(XKB_KEY_Down);
    alt_down.modifiers.alt = true;
    CHECK(browser.key(alt_down, now));
    CHECK(sidebar.cursor_folder() == dir.path / "a" / "inner");
    CHECK(labels(sidebar.places()) == std::vector<std::string>{"a", "b"});

    // Enter opens the folder.
    browser.key(key(XKB_KEY_Return), now);
    CHECK_FALSE(sidebar.focused());
    REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
    CHECK(browser.grid().folder()->path() == dir.path / "a" / "inner");

    // Off: the levels go, the cursor is back on a place.
    browser.key(key(XKB_KEY_F6), now);
    browser.set_sidebar_tree(false);
    CHECK(sidebar.tree() == nullptr);
    CHECK(sidebar.cursor_folder().empty());
    browser.key(key(XKB_KEY_Escape), now);
}

TEST_CASE("places: the sidebar's tree says why a folder does not unfold") {
    TempDir dir;
    fs::create_directories(dir.path / "a" / "locked");
    fs::create_directory_symlink(".", dir.path / "a" / "up");  // a itself
    EventLoop loop;
    nordend::core::WorkerPool pool{loop, 2};
    nordend::fs::DirectoryWatcher watcher{loop};
    Browser browser{loop,    pool,
                    watcher, nordend::fs::MimeDatabase::load(),
                    [] {},   [](nordend::ui::CursorShape /*shape*/) {}};
    const fs::path a = dir.path / "a";
    browser.set_places({{.label = "a", .path = a, .icon = "folder"}});
    browser.set_sidebar_tree(true);
    nordend::views::FolderTree& tree = *browser.sidebar().tree();
    const auto settled = [&] { return run_until(loop, [&] { return !tree.busy(); }); };
    tree.unfold(a, a);
    REQUIRE(settled());
    tree.unfold(a, a / "up");
    REQUIRE(settled());
    CHECK(browser.status_bar().message() == "“up” leads back to a folder above it");
    CHECK(tree.fold_of(a, a / "up", false) == nordend::views::FolderTree::Fold::failed);

    if (geteuid() == 0) {
        return;  // root reads it anyway
    }
    fs::permissions(a / "locked", fs::perms::none);
    tree.unfold(a, a / "locked");
    REQUIRE(settled());
    CHECK(browser.status_bar().message() == "“locked” could not be read: Permission denied");
    fs::permissions(a / "locked", fs::perms::owner_all);
}

TEST_CASE("fstab_mounts: points, sources, swap and / left out") {
    const std::vector<nordend::fs::FstabMount> mounts = nordend::fs::fstab_mounts(
        "# comment\n"
        "UUID=1234 / btrfs defaults 0 0\n"
        "/dev/sda2 none swap sw 0 0\n"
        "//nas/photos /mnt/nas\\040photos/ cifs nofail,_netdev 0 0\n"
        "\tnas:/export  /srv//data  nfs  noauto  0 0\n"
        "tmpfs /tmp tmpfs defaults 0 0\n"
        "proc /proc proc defaults 0 0\n"
        "UUID=5678 /mnt/old ignore defaults 0 0\n"
        "LABEL=data /mnt/data ext4\n"
        "broken line\n");
    REQUIRE(mounts.size() == 3);
    CHECK(mounts[0].source == "//nas/photos");
    CHECK(mounts[0].point == "/mnt/nas photos");
    CHECK(mounts[0].type == "cifs");
    CHECK(mounts[1].source == "nas:/export");
    CHECK(mounts[1].point == "/srv/data");
    CHECK(mounts[2].point == "/mnt/data");  // the options left out
}

TEST_CASE("missing_mount: at a point or under it, the file read again when it changes") {
    const TempDir dir;
    const std::filesystem::path share = dir.path / "share";
    std::filesystem::create_directories(share / "inside");
    const std::filesystem::path fstab =
        dir.write("fstab", "//nas/x " + share.string() + " cifs nofail 0 0\n");
    // Nothing mounted at share: what is there and under it is on the disk beneath.
    for (const std::filesystem::path& folder :
         {share, share / "", share / "inside", share / "new"}) {
        CAPTURE(folder);
        const std::optional<nordend::fs::FstabMount> missing =
            nordend::fs::missing_mount(fstab, folder);
        REQUIRE(missing.has_value());
        const nordend::fs::FstabMount found = missing.value_or(nordend::fs::FstabMount{});
        CHECK(found.point == share);
        CHECK(found.source == "//nas/x");
    }
    CHECK_FALSE(nordend::fs::missing_mount(fstab, dir.path));
    CHECK_FALSE(nordend::fs::missing_mount(fstab, dir.path / "share2"));
    CHECK_FALSE(nordend::fs::missing_mount(dir.path / "none", share));
    CHECK_FALSE(nordend::fs::missing_mount({}, share));
    CHECK(nordend::fs::unmounted_text({.source = "//nas/x", .point = share}) ==
          std::format("//nas/x is not mounted at {}: nothing was written there", share.string()));

    // A point that is not there has nothing mounted either.
    dir.write("fstab", "//nas/y " + (share / "gone").string() + " cifs nofail 0 0\n");
    CHECK(nordend::fs::missing_mount(fstab, share / "gone" / "x"));
    // /proc is always mounted: nothing missing.
    dir.write("fstab", "proc /proc procfs defaults 0 0\n");
    CHECK_FALSE(nordend::fs::missing_mount(fstab, "/proc/self"));
    CHECK_FALSE(nordend::fs::missing_mount(fstab, share));
}

TEST_CASE("missing_mount: through links, and a disk mounted deeper is no missing one") {
    const TempDir dir;
    const std::filesystem::path real = dir.path / "real";
    std::filesystem::create_directories(real / "share" / "inside");
    std::filesystem::create_directory_symlink(real / "share", dir.path / "NAS");  // ~/NAS
    std::filesystem::create_directory_symlink(real, dir.path / "alias");          // /mnt -> var/mnt
    // A folder reached through a link, and a point written through one, still match.
    for (const std::filesystem::path& point : {real / "share", dir.path / "alias" / "share"}) {
        CAPTURE(point);
        const std::filesystem::path fstab =
            dir.write("fstab", "//nas/x " + point.string() + " cifs nofail 0 0\n");
        CHECK(nordend::fs::missing_mount(fstab, dir.path / "NAS" / "inside"));
        CHECK(nordend::fs::missing_mount(fstab, real / "share" / "inside"));
        CHECK(nordend::fs::missing_mount(fstab, dir.path / "alias" / "share"));
    }

    // A point inside another follows the outer one's links, without looking into it.
    const std::filesystem::path nested = dir.write(
        "fstab", "//nas/x " + (dir.path / "alias" / "share").string() +
                     " cifs nofail 0 0\n//nas/y " +
                     (dir.path / "alias" / "share" / "inside").string() + " cifs nofail 0 0\n");
    const std::optional<nordend::fs::FstabMount> deeper =
        nordend::fs::missing_mount(nested, real / "share" / "inside" / "x");
    REQUIRE(deeper.has_value());
    CHECK(deeper.value_or(nordend::fs::FstabMount{}).source == "//nas/y");

    // A file system mounted below a point with nothing mounted: what is on it is no disk beneath.
    if (nordend::fs::is_mount_point_at(AT_FDCWD, "/sys/fs/cgroup") &&
        !nordend::fs::is_mount_point_at(AT_FDCWD, "/sys/fs")) {
        const std::filesystem::path fstab = dir.write("fstab", "fake /sys/fs none defaults 0 0\n");
        CHECK(nordend::fs::missing_mount(fstab, "/sys/fs"));
        CHECK_FALSE(nordend::fs::missing_mount(fstab, "/sys/fs/cgroup"));
        CHECK_FALSE(nordend::fs::missing_mount(fstab, "/sys/fs/cgroup/not-there"));
    }
}

TEST_CASE("missing_mount: systemd snapshot, fstab precedence, links and concurrency") {
    struct SystemdMountsGuard {
        SystemdMountsGuard() = default;

        ~SystemdMountsGuard() { nordend::fs::set_systemd_mounts({}); }

        SystemdMountsGuard(const SystemdMountsGuard&) = delete;
        SystemdMountsGuard& operator=(const SystemdMountsGuard&) = delete;
        SystemdMountsGuard(SystemdMountsGuard&&) = delete;
        SystemdMountsGuard& operator=(SystemdMountsGuard&&) = delete;
    };

    const SystemdMountsGuard reset_systemd;

    const TempDir dir;
    const std::filesystem::path real = dir.path / "real";
    const std::filesystem::path share = real / "share";
    std::filesystem::create_directories(share / "inside");
    std::filesystem::create_directory_symlink(real, dir.path / "alias");
    std::filesystem::create_directory_symlink(share, dir.path / "NAS");

    // Unmounted systemd network mount blocks writing even without an fstab file.
    nordend::fs::set_systemd_mounts({
        {.source = "//nas/systemd", .point = share / "", .type = "cifs"},
        {.source = "proc-share", .point = "/proc", .type = "nfs4"},
        {.source = "relative-ignored", .point = "relative/path", .type = "cifs"},
        {.source = "root-ignored", .point = "/", .type = "cifs"},
    });
    const auto published = nordend::fs::systemd_mounts();
    REQUIRE(published->size() == 2);
    CHECK((*published)[0].point == share);

    for (const std::filesystem::path& folder :
         {share, share / "inside", share / "new", dir.path / "NAS" / "inside"}) {
        CAPTURE(folder);
        const std::optional<nordend::fs::FstabMount> missing =
            nordend::fs::missing_mount({}, folder);
        REQUIRE(missing.has_value());
        const nordend::fs::FstabMount found = missing.value_or(nordend::fs::FstabMount{});
        CHECK(found.source == "//nas/systemd");
        CHECK(found.point == share);
        CHECK(found.type == "cifs");
    }
    // Missing fstab file still checks the systemd snapshot.
    CHECK(nordend::fs::missing_mount(dir.path / "no-fstab", share).has_value());
    // Mounted point (/proc) is never reported missing.
    CHECK_FALSE(nordend::fs::missing_mount({}, "/proc"));
    CHECK_FALSE(nordend::fs::missing_mount({}, "/proc/self"));
    // Unrelated folders are unaffected.
    CHECK_FALSE(nordend::fs::missing_mount({}, dir.path));

    // fstab takes precedence when both name the same point directly or via a parent symlink.
    const std::filesystem::path fstab_same =
        dir.write("fstab", "//nas/fstab " + share.string() + " cifs nofail 0 0\n");
    const std::optional<nordend::fs::FstabMount> from_fstab =
        nordend::fs::missing_mount(fstab_same, share / "inside");
    REQUIRE(from_fstab.has_value());
    CHECK(from_fstab.value_or(nordend::fs::FstabMount{}).source == "//nas/fstab");

    const std::filesystem::path fstab_link = dir.write(
        "fstab_link", "//nas/fstab-link " + (dir.path / "alias" / "share").string() + " nfs4\n");
    const std::optional<nordend::fs::FstabMount> from_fstab_link =
        nordend::fs::missing_mount(fstab_link, share / "inside");
    REQUIRE(from_fstab_link.has_value());
    CHECK(from_fstab_link.value_or(nordend::fs::FstabMount{}).source == "//nas/fstab-link");

    // Removing the entry from fstab falls back to the systemd snapshot.
    dir.write("fstab", "# empty now\n");
    const std::optional<nordend::fs::FstabMount> fallback =
        nordend::fs::missing_mount(fstab_same, share / "inside");
    REQUIRE(fallback.has_value());
    CHECK(fallback.value_or(nordend::fs::FstabMount{}).source == "//nas/systemd");

    // Symlink alias override: fstab uses the canonical path (deeper), systemd uses a symlinked
    // parent plus a nested mount beneath the symlink; fstab wins on the outer point and the
    // nested point still resolves cleanly through the preserved alias.
    const std::filesystem::path deep_parent = dir.path / "a" / "b";
    const std::filesystem::path deep_real = deep_parent / "real_mount";
    std::filesystem::create_directories(deep_real / "sub");
    std::filesystem::create_directory_symlink(deep_parent, dir.path / "slink");
    const std::filesystem::path fstab_deep =
        dir.write("fstab_deep", "//nas/outer-fstab " + deep_real.string() + " cifs nofail 0 0\n");
    nordend::fs::set_systemd_mounts({
        {.source = "//nas/outer-systemd",
         .point = dir.path / "slink" / "real_mount",
         .type = "cifs"},
        {.source = "//nas/inner-systemd",
         .point = dir.path / "slink" / "real_mount" / "sub",
         .type = "cifs"},
    });
    const std::optional<nordend::fs::FstabMount> outer_res =
        nordend::fs::missing_mount(fstab_deep, deep_real);
    REQUIRE(outer_res.has_value());
    CHECK(outer_res.value_or(nordend::fs::FstabMount{}).source == "//nas/outer-fstab");
    const std::optional<nordend::fs::FstabMount> inner_res =
        nordend::fs::missing_mount(fstab_deep, deep_real / "sub" / "x");
    REQUIRE(inner_res.has_value());
    CHECK(inner_res.value_or(nordend::fs::FstabMount{}).source == "//nas/inner-systemd");

    // Clearing the systemd snapshot stops reporting it.
    nordend::fs::set_systemd_mounts({});
    CHECK_FALSE(nordend::fs::missing_mount({}, share));
    CHECK_FALSE(nordend::fs::missing_mount(fstab_same, share));

    // Concurrent publication on the loop thread while workers query missing_mount() (TSan).
    std::atomic<bool> stop{false};
    std::atomic<int> ready{0};
    std::atomic<int> reads{0};
    std::atomic<int> mismatches{0};
    std::vector<std::thread> workers;
    workers.reserve(4);
    for (int worker = 0; worker < 4; ++worker) {
        workers.emplace_back([&] {
            ready.fetch_add(1, std::memory_order_release);
            while (!stop.load(std::memory_order_acquire)) {
                const auto snap = nordend::fs::systemd_mounts();
                static_cast<void>(snap->size());
                const auto res = nordend::fs::missing_mount(fstab_same, share / "inside");
                if (res && res->point != share) {
                    mismatches.fetch_add(1, std::memory_order_relaxed);
                }
                reads.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }
    while (ready.load(std::memory_order_acquire) < 4) {
        std::this_thread::yield();
    }
    for (int iter = 0; iter < 150; ++iter) {
        if (iter % 2 == 0) {
            nordend::fs::set_systemd_mounts(
                {{.source = "//nas/iter", .point = share, .type = "nfs4"}});
        } else {
            nordend::fs::set_systemd_mounts({});
        }
        if (iter % 10 == 0) {
            std::this_thread::yield();
        }
    }
    while (reads.load(std::memory_order_relaxed) < 40) {
        std::this_thread::yield();
    }
    stop.store(true, std::memory_order_release);
    for (std::thread& worker : workers) {
        worker.join();
    }
    CHECK(mismatches.load() == 0);
    CHECK(reads.load() >= 40);
}

TEST_CASE("places: sidebar disk usage skips remote mounts from mountinfo and coalesces refreshes") {
    const TempDir dir;
    const fs::path local = dir.path / "local";
    const fs::path local2 = dir.path / "local2";
    const fs::path nas = dir.path / "nas";
    const fs::path auto_nas = dir.path / "auto";
    fs::create_directories(local);
    fs::create_directories(local2);
    fs::create_directories(nas);
    fs::create_directories(auto_nas);
    const fs::path table = dir.path / "mountinfo";
    std::ofstream{table} << "22 1 0:21 / / rw - ext4 /dev/sda1 rw\n"
                         << "30 22 0:30 / " << local.string() << " rw - ext4 /dev/sda2 rw\n"
                         << "31 22 0:31 / " << local2.string() << " rw - fuseblk /dev/sdb1 rw\n"
                         << "32 22 0:32 / " << nas.string() << " rw - nfs4 server:/share rw\n"
                         << "33 22 0:33 / " << auto_nas.string() << " rw - autofs systemd-1 rw\n";

    EventLoop loop;
    nordend::core::WorkerPool pool{loop, 1};
    nordend::fs::DirectoryWatcher watcher{loop};
    Browser browser{loop,    pool,
                    watcher, nordend::fs::MimeDatabase::load(),
                    [] {},   [](nordend::ui::CursorShape /*shape*/) {}};
    browser.set_mountinfo(table);

    const auto make_drive = [](std::string label, const fs::path& path) {
        Place p;
        p.section = Place::Section::drives;
        p.label = std::move(label);
        p.path = path;
        p.disk.mounted = true;
        return p;
    };

    // Hold the single worker thread so repeated refreshes coalesce to one follow-up pass.
    std::atomic<bool> worker_in{false};
    std::atomic<bool> release{false};
    pool.submit(
        nordend::core::Priority::visible,
        [&](const nordend::core::CancelToken&) {
            worker_in.store(true, std::memory_order_release);
            while (!release.load(std::memory_order_acquire)) {
                std::this_thread::sleep_for(1ms);
            }
            return 0;
        },
        [](int) {});
    while (!worker_in.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }

    browser.set_places(
        {make_drive("local", local), make_drive("nas", nas), make_drive("auto", auto_nas)});
    // Subsequent updates while the first measurement is pending must coalesce into one follow-up.
    browser.set_places({make_drive("local", local)});
    browser.set_places({make_drive("local", local), make_drive("local2", local2),
                        make_drive("nas", nas), make_drive("auto", auto_nas)});
    release.store(true, std::memory_order_release);

    REQUIRE(run_until(loop, [&] {
        const auto& usage = browser.sidebar().disk_usage();
        return usage.contains(local) && usage.contains(local2);
    }));
    const auto& usage = browser.sidebar().disk_usage();
    CHECK(usage.contains(local));
    CHECK(usage.contains(local2));
    CHECK_FALSE(usage.contains(nas));
    CHECK_FALSE(usage.contains(auto_nas));
}

TEST_CASE("sidebar: cursor stays on its folder of a disk mounted at two") {
    nordend::views::Sidebar sidebar{[] {}, [](nordend::ui::CursorShape) {}, [](const Place&) {}};
    const auto mounted = [](const char* path) {
        return Place{.section = Place::Section::drives,
                     .label = "Backup",
                     .path = path,
                     .icon = "usb",
                     .disk = {.volume = "/dev/sdb1", .mounted = true}};
    };
    sidebar.set_places({mounted("/mnt/a"), mounted("/mnt/b")});
    sidebar.set_focused(true);
    nordend::ui::KeyEvent down;
    down.keysym = XKB_KEY_Down;
    sidebar.key(down);
    REQUIRE(sidebar.cursor() == 1);

    sidebar.set_places({mounted("/mnt/a"), mounted("/mnt/b")});
    CHECK(sidebar.cursor() == 1);

    // That folder unmounted: the disk's other one.
    sidebar.set_places({mounted("/mnt/c"), mounted("/mnt/a")});
    CHECK(sidebar.cursor() == 0);
}

TEST_CASE("sidebar: cursor stays on the same unmounted drive and section across set_places") {
    nordend::views::Sidebar sidebar{[] {}, [](nordend::ui::CursorShape) {}, [](const Place&) {}};

    const Place home{
        .section = Place::Section::places, .label = "Home", .path = "/home/user", .icon = "home"};
    const Place bookmark_home{.section = Place::Section::bookmarks,
                              .label = "Home",
                              .path = "/home/user",
                              .icon = "folder"};
    const Place drive_a{
        .section = Place::Section::drives,
        .label = "Backup",
        .path = {},
        .icon = "usb",
        .disk = {.volume = "/org/freedesktop/UDisks2/block_devices/sdb1", .mounted = false}};
    const Place drive_b{
        .section = Place::Section::drives,
        .label = "Photos",
        .path = {},
        .icon = "usb",
        .disk = {.volume = "/org/freedesktop/UDisks2/block_devices/sdc1", .mounted = false}};

    const auto press = [&sidebar](xkb_keysym_t keysym) {
        nordend::ui::KeyEvent event;
        event.keysym = keysym;
        sidebar.key(event);
    };
    sidebar.set_places({home, bookmark_home, drive_a, drive_b});
    sidebar.set_focused(true);
    // Move cursor to drive_b (index 3).
    press(XKB_KEY_Down);
    press(XKB_KEY_Down);
    press(XKB_KEY_Down);
    REQUIRE(sidebar.cursor() == 3);

    // Refreshing places must keep the cursor on drive_b rather than jumping to drive_a.
    sidebar.set_places({home, bookmark_home, drive_a, drive_b});
    CHECK(sidebar.cursor() == 3);

    // Mounting drive_b keeps the cursor on it by volume id.
    Place drive_b_mounted = drive_b;
    drive_b_mounted.path = "/run/media/user/Photos";
    drive_b_mounted.disk.mounted = true;
    sidebar.set_places({home, bookmark_home, drive_a, drive_b_mounted});
    CHECK(sidebar.cursor() == 3);

    // Cursor on a bookmark with the same path as a place stays in bookmarks.
    press(XKB_KEY_Up);
    press(XKB_KEY_Up);
    REQUIRE(sidebar.cursor() == 1);
    sidebar.set_places({home, bookmark_home, drive_a, drive_b_mounted});
    CHECK(sidebar.cursor() == 1);
}
