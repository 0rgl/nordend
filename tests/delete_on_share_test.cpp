#include <algorithm>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include <vector>
#include <xkbcommon/xkbcommon-keysyms.h>

#include <doctest/doctest.h>

#include "nordend/core/event_loop.hpp"
#include "nordend/core/worker_pool.hpp"
#include "nordend/fs/directory_watcher.hpp"
#include "nordend/fs/measure.hpp"
#include "nordend/fs/mime.hpp"
#include "nordend/fs/search.hpp"
#include "nordend/fs/trash.hpp"
#include "nordend/views/browser.hpp"
#include "nordend/views/confirm_dialog.hpp"
#include "nordend/views/folder.hpp"
#include "temp_dir.hpp"

using nordend::core::EventLoop;
using nordend::core::WorkerPool;
using nordend::fs::DirectoryWatcher;
using nordend::fs::MimeDatabase;
using nordend::fs::TrashSources;
using nordend::test::TempDir;
using nordend::views::Browser;
using nordend::views::ConfirmDialog;
using nordend::views::Folder;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

namespace {

void make(const fs::path& file, std::string_view text = "data") {
    fs::create_directories(file.parent_path());
    std::ofstream{file} << text;
}

std::vector<std::string> listing(const fs::path& directory) {
    std::vector<std::string> names;
    for (const fs::directory_entry& entry : fs::directory_iterator{directory}) {
        names.push_back(entry.path().filename().string());
    }
    std::ranges::sort(names);
    return names;
}

const std::shared_ptr<const MimeDatabase>& mime() {
    static const std::shared_ptr<const MimeDatabase> kDatabase = MimeDatabase::load();
    return kDatabase;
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

nordend::ui::KeyEvent key(xkb_keysym_t keysym, nordend::ui::Modifiers modifiers = {},
                          bool repeat = false) {
    nordend::ui::KeyEvent event;
    event.keysym = keysym;
    event.modifiers = modifiers;
    event.repeat = repeat;
    return event;
}

std::string mount_line(int id, const fs::path& point, std::string_view type) {
    struct stat info{};
    REQUIRE(::stat(point.c_str(), &info) == 0);
    return std::format("{} 1 {}:{} / {} rw - {} source rw\n", id, major(info.st_dev),
                       minor(info.st_dev), fs::canonical(point).string(), type);
}

struct ShareFixture {
    TempDir dir;
    fs::path home = dir.path / "home";
    fs::path local = dir.path / "local";
    fs::path gvfs = dir.path / "gvfs";
    fs::path sftp = gvfs / "sftp:host=nas";
    fs::path smb = gvfs / "smb-share:server=nas,share=docs";
    fs::path phone = gvfs / "mtp:host=Pixel" / "DCIM";
    fs::path kio = dir.path / "kio" / "sftp" / "nas";
    fs::path cifs = dir.path / "cifs";
    fs::path nfs = dir.path / "nfs";
    fs::path local_link = local / "share-link.pdf";
    fs::path dir_link = dir.path / "nas-link";
    fs::path table = dir.path / "mountinfo";

    TrashSources before = nordend::fs::trash_sources();
    TrashSources sources{
        .home = home / ".local/share/Trash", .tops = std::vector<fs::path>{}, .uid = ::geteuid()};
    EventLoop loop;
    WorkerPool pool{loop, 2};
    DirectoryWatcher watcher{loop};
    std::unique_ptr<Browser> browser;

    ShareFixture() {
        fs::create_directories(home);
        fs::create_directories(local);
        fs::create_directories(sftp);
        fs::create_directories(smb);
        fs::create_directories(phone);
        fs::create_directories(kio);
        fs::create_directories(cifs);
        fs::create_directories(nfs);

        make(sftp / "report.pdf", "pdf");
        make(sftp / "keep.txt", "keep");
        make(sftp / "P1.ORF", "raw");
        make(sftp / "P1.ORF.xmp", "sidecar");
        make(sftp / "docs" / "a.txt", "inside-a");
        make(sftp / "docs" / "b.txt", "inside-b");
        make(smb / "sheet.ods", "ods");
        make(phone / "IMG_0001.JPG", "photo");
        make(kio / "kio.txt", "kio");
        make(cifs / "cifs.txt", "cifs");
        make(nfs / "nfs.txt", "nfs");
        make(local / "note.txt", "local");
        fs::create_symlink(sftp / "report.pdf", local_link);
        fs::create_directory_symlink(sftp, dir_link);

        std::ofstream{table} << mount_line(10, gvfs, "fuse.gvfsd-fuse")
                             << mount_line(11, dir.path / "kio", "fuse.kio-fuse")
                             << mount_line(12, cifs, "cifs") << mount_line(13, nfs, "nfs4");

        nordend::fs::set_trash_sources(sources);
        browser = std::make_unique<Browser>(
            loop, pool, watcher, mime(), [] {}, [](nordend::ui::CursorShape) {});
        browser->set_home_trash(sources.home);
        browser->set_mountinfo(table);
        browser->set_places(
            {{.label = "Home", .path = home, .icon = "home"},
             {.label = "Trash", .path = nordend::fs::trash_path(), .icon = "trash"}});
    }

    ~ShareFixture() {
        browser.reset();
        nordend::fs::set_trash_sources(before);
    }

    ShareFixture(const ShareFixture&) = delete;
    ShareFixture& operator=(const ShareFixture&) = delete;
    ShareFixture(ShareFixture&&) = delete;
    ShareFixture& operator=(ShareFixture&&) = delete;

    bool settle() {
        return run_until(loop, [&] { return !browser->loading(); });
    }

    bool press(const nordend::ui::KeyEvent& event) const {
        return browser->key(event, Browser::Clock::now());
    }

    std::shared_ptr<Folder> show(const fs::path& directory, const std::string& cursor_on = {},
                                 Browser::Mode mode = Browser::Mode::details) {
        browser->confirm_dialog().close();
        browser->context_menu().close();
        browser->quick_look().close();
        browser->open(directory);
        browser->set_mode(mode);
        REQUIRE(settle());
        std::shared_ptr<Folder> folder;
        switch (mode) {
            case Browser::Mode::columns:
                folder = browser->columns().focused_folder();
                break;
            case Browser::Mode::grid:
                folder = browser->grid().folder();
                break;
            case Browser::Mode::details:
                folder = browser->details().folder();
                break;
        }
        REQUIRE(folder != nullptr);
        if (!cursor_on.empty()) {
            folder->select_name(cursor_on);
            REQUIRE(run_until(loop, [&] {
                return folder->cursor_entry() != nullptr &&
                       folder->cursor_entry()->name == cursor_on;
            }));
        }
        return folder;
    }

    const nordend::views::MenuItem* find_menu_item(std::string_view id) const {
        const auto& items = browser->context_menu().items();
        const auto it = std::ranges::find(items, id, &nordend::views::MenuItem::id);
        return it == items.end() ? nullptr : &(*it);
    }
};

}  // namespace

TEST_CASE("share delete: card instead of trash error, Enter/Escape/repeat keep, Delete removes") {
    ShareFixture f;
    f.show(f.sftp, "report.pdf");
    ConfirmDialog& card = f.browser->confirm_dialog();

    CHECK(f.press(key(XKB_KEY_Delete)));
    REQUIRE(card.is_open());
    CHECK(card.title() == "Delete “report.pdf” from the server?");
    CHECK(card.note() == "The share has no trash Nordend can use. This cannot be undone here.");
    CHECK(card.default_button() == ConfirmDialog::Default::cancel);
    CHECK(card.action_label() == "Delete");
    REQUIRE(f.settle());

    // Repeated Delete and a second Delete neither confirm nor dismiss the card.
    CHECK(f.press(key(XKB_KEY_Delete, {}, true)));
    CHECK(card.is_open());
    CHECK(f.press(key(XKB_KEY_Delete, {}, false)));
    CHECK(card.is_open());
    CHECK(fs::exists(f.sftp / "report.pdf"));

    // Enter cancels when Default::cancel is set; nothing is deleted.
    CHECK(f.press(key(XKB_KEY_Return)));
    CHECK_FALSE(card.is_open());
    REQUIRE(f.settle());
    CHECK(fs::exists(f.sftp / "report.pdf"));

    // Escape cancels too; nothing is deleted.
    CHECK(f.press(key(XKB_KEY_Delete)));
    REQUIRE(card.is_open());
    CHECK(f.press(key(XKB_KEY_Escape)));
    CHECK_FALSE(card.is_open());
    REQUIRE(f.settle());
    CHECK(fs::exists(f.sftp / "report.pdf"));

    // Explicit click on Delete removes the file without using the trash.
    CHECK(f.press(key(XKB_KEY_Delete)));
    REQUIRE(card.is_open());
    REQUIRE(f.settle());
    card.confirm();
    CHECK_FALSE(card.is_open());
    REQUIRE(f.settle());
    CHECK_FALSE(fs::exists(f.sftp / "report.pdf"));
    CHECK(fs::exists(f.sftp / "keep.txt"));
    CHECK_FALSE(fs::exists(f.sources.home / "files" / "report.pdf"));
}

TEST_CASE("share delete: all seven gvfs network share types open the server delete card") {
    ShareFixture f;
    for (const char* share_name :
         {"smb-share:server=nas,share=pub", "sftp:host=box", "ftp:host=ftp.example",
          "ftps:host=ftp.example", "ftpis:host=ftp.example", "dav:host=cloud.example,ssl=false",
          "davs:host=cloud.example"}) {
        CAPTURE(share_name);
        const fs::path share = f.gvfs / share_name;
        make(share / "item.txt", "hello");
        f.show(share, "item.txt");
        ConfirmDialog& card = f.browser->confirm_dialog();

        CHECK(f.press(key(XKB_KEY_Delete)));
        REQUIRE(card.is_open());
        CHECK(card.title() == "Delete “item.txt” from the server?");
        CHECK(card.note() == "The share has no trash Nordend can use. This cannot be undone here.");
        CHECK(card.default_button() == ConfirmDialog::Default::cancel);
        CHECK(f.press(key(XKB_KEY_Escape)));
        REQUIRE(f.settle());
        CHECK(fs::exists(share / "item.txt"));
    }
}

TEST_CASE("share delete: folder, multiple items, and darktable sidecar") {
    ShareFixture f;
    ConfirmDialog& card = f.browser->confirm_dialog();

    // Folder with files inside.
    f.show(f.sftp, "docs");
    CHECK(f.press(key(XKB_KEY_Delete)));
    REQUIRE(card.is_open());
    CHECK(card.title() == "Delete “docs” from the server?");
    CHECK(card.default_button() == ConfirmDialog::Default::cancel);
    REQUIRE(f.settle());
    CHECK(card.detail().contains("3 files and folders in all"));
    card.confirm();
    REQUIRE(f.settle());
    CHECK_FALSE(fs::exists(f.sftp / "docs"));

    // Photo with its darktable sidecar.
    f.show(f.sftp, "P1.ORF");
    CHECK(f.press(key(XKB_KEY_Delete)));
    REQUIRE(card.is_open());
    CHECK(card.title() == "Delete “P1.ORF” from the server?");
    REQUIRE(f.settle());
    CHECK(card.detail().starts_with("With its darktable sidecar · "));
    card.confirm();
    REQUIRE(f.settle());
    CHECK_FALSE(fs::exists(f.sftp / "P1.ORF"));
    CHECK_FALSE(fs::exists(f.sftp / "P1.ORF.xmp"));

    // Several selected files: plural title, Enter does not delete, explicit Delete removes both.
    const std::shared_ptr<Folder> folder = f.show(f.sftp, "keep.txt");
    folder->select_all();
    REQUIRE(folder->selected_count() == 2);
    CHECK(f.press(key(XKB_KEY_Delete)));
    REQUIRE(card.is_open());
    CHECK(card.title() == "Delete 2 items from the server?");
    CHECK(card.default_button() == ConfirmDialog::Default::cancel);
    CHECK(f.press(key(XKB_KEY_Return)));
    CHECK_FALSE(card.is_open());
    REQUIRE(f.settle());
    CHECK(fs::exists(f.sftp / "keep.txt"));
    CHECK(fs::exists(f.sftp / "report.pdf"));

    CHECK(f.press(key(XKB_KEY_Delete)));
    REQUIRE(card.is_open());
    REQUIRE(f.settle());
    card.confirm();
    REQUIRE(f.settle());
    CHECK_FALSE(fs::exists(f.sftp / "keep.txt"));
    CHECK_FALSE(fs::exists(f.sftp / "report.pdf"));
}

TEST_CASE("share delete: local symlink to share goes to trash; file opened through link deletes") {
    ShareFixture f;
    ConfirmDialog& card = f.browser->confirm_dialog();

    // A local symlink pointing onto a share is a local file: menu says Move to Trash and Delete
    // moves the symlink itself to the trash without touching the share file.
    f.show(f.local, "share-link.pdf");
    CHECK(f.press(key(XKB_KEY_Menu)));
    REQUIRE(f.browser->context_menu().is_open());
    const nordend::views::MenuItem* const local_trash = f.find_menu_item("trash");
    REQUIRE(local_trash != nullptr);
    CHECK(local_trash->label == "Move to Trash");
    f.browser->context_menu().close();

    CHECK(f.press(key(XKB_KEY_Delete)));
    CHECK_FALSE(card.is_open());
    REQUIRE(f.settle());
    CHECK_FALSE(fs::exists(fs::symlink_status(f.local_link)));
    CHECK(fs::exists(f.sftp / "report.pdf"));
    CHECK(fs::exists(fs::symlink_status(f.sources.home / "files" / "share-link.pdf")));

    // Entering the share through a local directory symlink: files inside are on the share.
    f.show(f.dir_link, "report.pdf");
    CHECK(f.press(key(XKB_KEY_Delete)));
    REQUIRE(card.is_open());
    CHECK(card.title() == "Delete “report.pdf” from the server?");
    CHECK(card.default_button() == ConfirmDialog::Default::cancel);
    REQUIRE(f.settle());
    card.confirm();
    REQUIRE(f.settle());
    CHECK_FALSE(fs::exists(f.sftp / "report.pdf"));

    // If that local symlink is retargeted to a local folder after opening, Delete refuses instead
    // of permanently deleting local files.
    make(f.local / "keep.txt", "local-keep");
    f.show(f.dir_link, "keep.txt");
    fs::remove(f.dir_link);
    fs::create_directory_symlink(f.local, f.dir_link);
    CHECK(f.press(key(XKB_KEY_Delete)));
    REQUIRE(f.settle());
    CHECK_FALSE(card.is_open());
    CHECK(fs::exists(f.local / "keep.txt"));
    CHECK(f.browser->status_bar().message() == "No longer on a network share: nothing was deleted");
}

TEST_CASE("share delete: search results of a folder on a share") {
    ShareFixture f;
    const ConfirmDialog& card = f.browser->confirm_dialog();
    f.show(nordend::fs::search_path(f.sftp, "a.txt"), "docs/a.txt");
    CHECK(f.press(key(XKB_KEY_Delete)));
    REQUIRE(card.is_open());
    CHECK(card.title() == "Delete “a.txt” from the server?");
    CHECK(card.default_button() == ConfirmDialog::Default::cancel);
    REQUIRE(f.settle());
    f.browser->confirm_dialog().confirm();
    REQUIRE(f.settle());
    CHECK_FALSE(fs::exists(f.sftp / "docs" / "a.txt"));
    CHECK(fs::exists(f.sftp / "docs" / "b.txt"));

    // Of a local folder: to the trash, as before.
    f.show(nordend::fs::search_path(f.local, "note"), "note.txt");
    CHECK(f.press(key(XKB_KEY_Delete)));
    CHECK_FALSE(card.is_open());
    REQUIRE(f.settle());
    CHECK(fs::exists(f.sources.home / "files" / "note.txt"));
}

TEST_CASE("share delete: menu, palette, Quick Look, and all views") {
    ShareFixture f;
    ConfirmDialog& card = f.browser->confirm_dialog();

    // Context menu shows "Delete from Server…" on a share and triggers the card.
    f.show(f.smb, "sheet.ods");
    CHECK(f.press(key(XKB_KEY_Menu)));
    REQUIRE(f.browser->context_menu().is_open());
    const nordend::views::MenuItem* const trash_item = f.find_menu_item("trash");
    REQUIRE(trash_item != nullptr);
    CHECK(trash_item->label == "Delete from Server…");
    const std::function<void()> menu_action = trash_item->action;
    f.browser->context_menu().close();
    menu_action();
    REQUIRE(card.is_open());
    CHECK(card.title() == "Delete “sheet.ods” from the server?");
    CHECK(card.default_button() == ConfirmDialog::Default::cancel);
    CHECK(f.press(key(XKB_KEY_Escape)));
    REQUIRE(f.settle());

    // Command palette offers "Delete from Server…".
    const auto palette = f.browser->palette_items();
    const auto it = std::ranges::find(palette, "command:trash", &nordend::views::PaletteItem::id);
    REQUIRE(it != palette.end());
    CHECK(it->label == "Delete from Server…");
    it->action();
    REQUIRE(card.is_open());
    CHECK(card.title() == "Delete “sheet.ods” from the server?");
    CHECK(f.press(key(XKB_KEY_Escape)));
    REQUIRE(f.settle());

    // All three views (columns, grid, details).
    for (const Browser::Mode mode :
         {Browser::Mode::columns, Browser::Mode::grid, Browser::Mode::details}) {
        CAPTURE(mode);
        f.show(f.smb, "sheet.ods", mode);
        CHECK(f.press(key(XKB_KEY_Delete)));
        REQUIRE(card.is_open());
        CHECK(card.title() == "Delete “sheet.ods” from the server?");
        CHECK(card.default_button() == ConfirmDialog::Default::cancel);
        CHECK(f.press(key(XKB_KEY_Escape)));
        REQUIRE(f.settle());
    }

    // Quick Look on a share: Delete opens the card; Enter/repeat keep; explicit Delete removes.
    f.show(f.sftp, "report.pdf");
    CHECK(f.press(key(XKB_KEY_space)));
    REQUIRE(f.browser->quick_look().is_open());
    CHECK(f.press(key(XKB_KEY_Delete)));
    REQUIRE(card.is_open());
    CHECK(card.title() == "Delete “report.pdf” from the server?");
    CHECK(card.default_button() == ConfirmDialog::Default::cancel);
    CHECK(f.press(key(XKB_KEY_Delete, {}, true)));
    CHECK(card.is_open());
    CHECK(f.press(key(XKB_KEY_Return)));
    CHECK_FALSE(card.is_open());
    CHECK(fs::exists(f.sftp / "report.pdf"));

    CHECK(f.press(key(XKB_KEY_Delete)));
    REQUIRE(card.is_open());
    REQUIRE(f.settle());
    card.confirm();
    REQUIRE(f.settle());
    CHECK_FALSE(fs::exists(f.sftp / "report.pdf"));
    CHECK(fs::exists(f.sftp / "keep.txt"));
}

TEST_CASE("share delete: unchanged paths (phone, non-gvfs, no-trash disk, Shift+Delete, pick)") {
    ShareFixture f;
    ConfirmDialog& card = f.browser->confirm_dialog();

    // Phone stays refused with no card.
    f.show(f.phone, "IMG_0001.JPG");
    CHECK(f.press(key(XKB_KEY_Delete)));
    CHECK_FALSE(card.is_open());
    CHECK(f.browser->status_bar().message() == nordend::fs::phone_read_only_text());
    CHECK(fs::exists(f.phone / "IMG_0001.JPG"));

    // Shift+Delete on a share keeps its permanent-delete wording and Enter-to-confirm default.
    f.show(f.sftp, "keep.txt");
    CHECK(f.press(key(XKB_KEY_Delete, {.shift = true})));
    REQUIRE(card.is_open());
    CHECK(card.title() == "Delete “keep.txt” permanently?");
    CHECK(card.note() == "Nothing goes to the trash: this cannot be undone.");
    CHECK(card.default_button() == ConfirmDialog::Default::action);
    CHECK(card.action_label().contains("↵"));
    CHECK(f.press(key(XKB_KEY_Return)));
    REQUIRE(f.settle());
    CHECK_FALSE(fs::exists(f.sftp / "keep.txt"));

    // Ordinary disk with no usable trash, plus kio-fuse, cifs and NFS, keep failing through trash
    // instead of opening the permanent-delete card.
    const fs::path blocker = f.dir.path / "not-a-dir";
    make(blocker, "block");
    f.browser->set_home_trash(blocker / "Trash");
    for (const auto& [folder_path, file_name] : std::vector<std::pair<fs::path, std::string>>{
             {f.local, "note.txt"}, {f.kio, "kio.txt"}, {f.cifs, "cifs.txt"}, {f.nfs, "nfs.txt"}}) {
        CAPTURE(folder_path);
        f.browser->status_bar().clear_message();
        f.show(folder_path, file_name);
        CHECK(f.press(key(XKB_KEY_Delete)));
        CHECK_FALSE(card.is_open());
        REQUIRE(f.settle());
        CHECK_FALSE(f.browser->status_bar().message().empty());
        CHECK(fs::exists(folder_path / file_name));
    }

    // Selecting a share mount root inside the gvfs directory itself does not open the card.
    f.show(f.gvfs, "sftp:host=nas");
    CHECK(f.press(key(XKB_KEY_Delete)));
    CHECK_FALSE(card.is_open());
    REQUIRE(f.settle());
    CHECK(fs::exists(f.sftp / "report.pdf"));

    // File chooser mode (--pick) stays unchanged: Move to Trash in menu and no server delete card.
    Browser::Pick pick;
    f.browser->set_pick(pick, [](Browser::Picked) {}, [] {});
    f.show(f.sftp, "report.pdf");
    CHECK(f.press(key(XKB_KEY_Menu)));
    REQUIRE(f.browser->context_menu().is_open());
    const nordend::views::MenuItem* const pick_trash = f.find_menu_item("trash");
    REQUIRE(pick_trash != nullptr);
    CHECK(pick_trash->label == "Move to Trash");
    f.browser->context_menu().close();
    CHECK(f.press(key(XKB_KEY_Delete)));
    CHECK_FALSE(card.is_open());
    REQUIRE(f.settle());
    CHECK(fs::exists(f.sftp / "report.pdf"));
    CHECK(listing(f.sftp).size() >= 1);
}

TEST_CASE("share delete: which paths are on a share") {
    using nordend::fs::is_gvfs_share_path;

    const std::string table =
        "22 1 0:21 / / rw - ext4 /dev/nvme0n1p2 rw\n"
        "30 22 0:30 / /run/user/1000/gvfs rw - fuse.gvfsd-fuse gvfsd-fuse rw\n"
        "31 22 0:31 / /run/user/1000/kio-fuse-abc rw - fuse.kio-fuse kio-fuse rw\n"
        "32 22 0:32 / /mnt/cifs rw - cifs //nas/share rw\n"
        "33 22 0:33 / /mnt/nfs rw - nfs4 nas:/export rw\n";

    // Every type of share, those found with DNS-SD too.
    for (const char* path : {"/run/user/1000/gvfs/smb-share:server=nas,share=docs/a.txt",
                             "/run/user/1000/gvfs/sftp:host=nas/a.txt",
                             "/run/user/1000/gvfs/ftp:host=example.com/pub/a.txt",
                             "/run/user/1000/gvfs/ftps:host=example.com/a.txt",
                             "/run/user/1000/gvfs/ftpis:host=example.com/a.txt",
                             "/run/user/1000/gvfs/dav:host=cloud.example,ssl=false/a.txt",
                             "/run/user/1000/gvfs/davs:host=cloud.example/a.txt",
                             "/run/user/1000/gvfs/davs+sd:host=cloud/a.txt"}) {
        CAPTURE(path);
        CHECK(is_gvfs_share_path(table, path));
    }

    // A share's top is on it, the folder of all shares is not.
    CHECK(is_gvfs_share_path(table, "/run/user/1000/gvfs/sftp:host=nas"));
    CHECK_FALSE(is_gvfs_share_path(table, "/run/user/1000/gvfs"));

    // Phones, smb-server, non-gvfs mounts, and local folders with matching names stay false.
    for (const char* path :
         {"/run/user/1000/gvfs/mtp:host=Pixel/DCIM/a.jpg",
          "/run/user/1000/gvfs/gphoto2:host=usb/DCIM/a.jpg",
          "/run/user/1000/gvfs/afc:host=00008110/a.jpg",
          "/run/user/1000/gvfs/smb-server:server=nas/share", "/run/user/1000/gvfs/sftp:/a.txt",
          "/run/user/1000/kio-fuse-abc/sftp/nas/a.txt", "/mnt/cifs/a.txt", "/mnt/nfs/a.txt",
          "/home/me/sftp:host=nas/a.txt", "relative/sftp:host=nas/a.txt"}) {
        CAPTURE(path);
        CHECK_FALSE(is_gvfs_share_path(table, path));
    }

    // Reached by a local link.
    const TempDir dir;
    const fs::path gvfs = dir.path / "gvfs";
    fs::create_directories(gvfs / "sftp:host=nas");
    fs::create_directory_symlink(gvfs / "sftp:host=nas", dir.path / "link");
    const std::string local_table = mount_line(10, gvfs, "fuse.gvfsd-fuse");
    CHECK(is_gvfs_share_path(local_table, dir.path / "link"));
    CHECK_FALSE(is_gvfs_share_path(local_table, dir.path));
}
