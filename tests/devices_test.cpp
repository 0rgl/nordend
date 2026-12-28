#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <utility>
#include <vector>
#include <xkbcommon/xkbcommon-keysyms.h>

#include <doctest/doctest.h>

#include "nordend/core/event_loop.hpp"
#include "nordend/core/worker_pool.hpp"
#include "nordend/fs/directory_watcher.hpp"
#include "nordend/fs/mime.hpp"
#include "nordend/fs/places.hpp"
#include "nordend/platform/udisks.hpp"
#include "nordend/platform/volumes.hpp"
#include "nordend/views/browser.hpp"
#include "temp_dir.hpp"

using nordend::core::EventLoop;
using nordend::fs::Place;
using nordend::platform::UdisksObject;
using nordend::platform::Volume;
using nordend::test::TempDir;
using nordend::views::Browser;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

namespace {

bool run_until(EventLoop& loop, const std::function<bool()>& done,
               std::chrono::milliseconds limit = 5s) {
    bool ok = false;
    const auto poll = loop.add_timer(1ms, 1ms, [&] {
        if (done()) {
            ok = true;
            loop.quit(0);
        }
    });
    const auto watchdog = loop.add_timer(limit, 0ms, [&loop] { loop.quit(1); });
    loop.run();
    loop.remove(poll);
    loop.remove(watchdog);
    return ok;
}

UdisksObject drive(std::string path, std::string bus, bool removable = false) {
    UdisksObject object;
    object.path = std::move(path);
    object.drive_interface = true;
    object.connection_bus = std::move(bus);
    object.removable = removable;
    object.can_power_off = true;
    return object;
}

UdisksObject partition(std::string path, std::string drive, std::string label,
                       std::vector<fs::path> mounted = {}, bool system = false) {
    UdisksObject object;
    object.path = std::move(path);
    object.block = true;
    object.filesystem = true;
    object.id_usage = "filesystem";
    object.id_label = std::move(label);
    object.drive = std::move(drive);
    object.size = 500'107'862'016;
    object.hint_system = system;
    object.mount_points = std::move(mounted);
    return object;
}

// The author's machine, as udisks2 describes it.
std::vector<UdisksObject> machine() {
    const std::string usb = "/org/freedesktop/UDisks2/drives/JMicron";
    const std::string ssd = "/org/freedesktop/UDisks2/drives/SPCC";
    const std::string nvme = "/org/freedesktop/UDisks2/drives/Samsung";
    std::vector<UdisksObject> objects{
        drive(usb, "usb"),
        drive(ssd, ""),
        drive(nvme, ""),
        partition("/org/freedesktop/UDisks2/block_devices/sdb1", usb, "kinetic"),
        partition("/org/freedesktop/UDisks2/block_devices/sda", ssd, "DATA", {"/run/media/me/DATA"},
                  true),
        partition("/org/freedesktop/UDisks2/block_devices/nvme0n1p2", nvme, "", {}, true),
        partition("/org/freedesktop/UDisks2/block_devices/nvme0n1p3", nvme, "nordend", {"/"}, true),
    };
    // Swap, an encrypted container and a partition to ignore are never shown.
    UdisksObject swap = partition("/org/freedesktop/UDisks2/block_devices/zram0", "/", "");
    swap.id_usage = "other";
    UdisksObject crypto = partition("/org/freedesktop/UDisks2/block_devices/sdc1", usb, "");
    crypto.id_usage = "crypto";
    UdisksObject ignored = partition("/org/freedesktop/UDisks2/block_devices/sdb2", usb, "EFI");
    ignored.hint_ignore = true;
    objects.push_back(swap);
    objects.push_back(crypto);
    objects.push_back(ignored);
    return objects;
}

}  // namespace

TEST_CASE("volumes: the disks worth showing, named and told apart") {
    const std::vector<Volume> volumes = nordend::platform::volumes_from(machine());
    REQUIRE(volumes.size() == 3);
    // By name: the system's own unmounted partition is left out, the mounted ones stay.
    CHECK(volumes[0].name == "DATA");
    CHECK_FALSE(volumes[0].external);
    CHECK(volumes[0].mount_point == fs::path{"/run/media/me/DATA"});
    CHECK(volumes[1].name == "kinetic");
    CHECK(volumes[1].external);
    CHECK_FALSE(volumes[1].mount_point);
    CHECK(volumes[2].name == "nordend");

    CHECK(nordend::platform::size_name(500'107'862'016) == "500 GB Volume");
    CHECK(nordend::platform::size_name(2'000'398'934'016) == "2.0 TB Volume");
    CHECK(nordend::platform::size_name(31'000'000) == "31 MB Volume");
    UdisksObject unnamed = partition("/b/sdd1", "/", "");
    unnamed.size = 64'000'000'000;
    REQUIRE(nordend::platform::volumes_from({unnamed}).size() == 1);
    CHECK(nordend::platform::volumes_from({unnamed}).front().name == "64 GB Volume");
}

TEST_CASE("volumes: the file system's entry in Drives never becomes the disk mounted at /") {
    // A system running from a USB stick: its root is an external volume.
    const std::vector<Volume> volumes{{.object = "/org/freedesktop/UDisks2/block_devices/sdb2",
                                       .device = "/dev/sdb2",
                                       .name = "root",
                                       .drive = "/org/freedesktop/UDisks2/drives/stick",
                                       .external = true,
                                       .mount_point = std::filesystem::path{"/"},
                                       .image = {},
                                       .uuid = "1111-2222"}};
    const Place root{.section = Place::Section::drives,
                     .label = "File system",
                     .path = "/",
                     .icon = "server",
                     .disk = {},
                     .key = "filesystem"};
    const std::vector<Place> places = nordend::platform::with_volumes({root}, volumes);
    // No volume to unmount or eject from its menu or Ctrl+K, and its icon stays.
    REQUIRE(places.size() == 1);
    CHECK(places[0] == root);
}

TEST_CASE("volumes: the sidebar's drives learn their disks; a disk not mounted is added") {
    std::vector<UdisksObject> objects = machine();
    for (UdisksObject& object : objects) {
        if (object.path.ends_with("/sda")) {
            object.id_uuid = "6df6a1c2-0000-4000-8000-000000000001";
        } else if (object.path.ends_with("/sdb1")) {
            object.id_uuid = "0F1E-2D3C";
        }
    }
    const std::vector<Volume> volumes = nordend::platform::volumes_from(objects);
    std::vector<Place> places{
        {.section = Place::Section::places,
         .label = "Home",
         .path = "/home/me",
         .icon = "home",
         .disk = {}},
        {.section = Place::Section::drives,
         .label = "DATA",
         .path = "/run/media/me/DATA",
         .icon = "database",
         .disk = {}},
    };
    places = nordend::platform::with_volumes(std::move(places), volumes);
    REQUIRE(places.size() == 3);
    CHECK(places[0].disk.volume.empty());
    CHECK(places[1].disk.volume == "/org/freedesktop/UDisks2/block_devices/sda");
    CHECK(places[1].disk.mounted);
    CHECK_FALSE(places[1].disk.ejectable);
    CHECK(places[2].label == "kinetic");
    CHECK(places[2].path.empty());
    CHECK(places[2].icon == "usb");
    CHECK_FALSE(places[2].disk.mounted);
    CHECK(places[2].disk.ejectable);
    // The file system's UUID, for [sidebar] drives_order and drives_hidden.
    CHECK(places[0].disk.uuid.empty());
    CHECK(places[1].disk.uuid == "6df6a1c2-0000-4000-8000-000000000001");
    CHECK(places[2].disk.uuid == "0F1E-2D3C");
}

TEST_CASE("volumes: a volume mounted at multiple mount points matches every place") {
    const std::string usb = "/org/freedesktop/UDisks2/drives/Stick";
    UdisksObject part = partition("/org/freedesktop/UDisks2/block_devices/sdb1", usb, "BACKUP",
                                  {"/run/media/me/BACKUP", "/mnt/backup"});
    part.id_uuid = "AAAA-BBBB";
    const std::vector<Volume> volumes = nordend::platform::volumes_from({drive(usb, "usb"), part});
    REQUIRE(volumes.size() == 1);
    CHECK(volumes[0].mount_point == fs::path{"/run/media/me/BACKUP"});
    CHECK(volumes[0].mount_points == std::vector<fs::path>{"/run/media/me/BACKUP", "/mnt/backup"});

    std::vector<Place> places{
        {.section = Place::Section::drives,
         .label = "BACKUP",
         .path = "/run/media/me/BACKUP",
         .icon = "database"},
        {.section = Place::Section::drives,
         .label = "backup",
         .path = "/mnt/backup",
         .icon = "database"},
    };
    places = nordend::platform::with_volumes(std::move(places), volumes);
    REQUIRE(places.size() == 2);
    for (const Place& place : places) {
        CHECK(place.disk.volume == "/org/freedesktop/UDisks2/block_devices/sdb1");
        CHECK(place.disk.mounted);
        CHECK(place.disk.ejectable);
        CHECK(place.disk.uuid == "AAAA-BBBB");
        CHECK(place.icon == "usb");
    }
}

TEST_CASE("volumes: ejecting a drive unmounts every mounted file system on it") {
    std::vector<UdisksObject> objects = machine();
    objects.push_back(partition("/org/freedesktop/UDisks2/block_devices/sdb3",
                                "/org/freedesktop/UDisks2/drives/JMicron", "photos",
                                {"/run/media/me/photos"}));
    objects[3].mount_points = {"/run/media/me/kinetic"};
    const std::vector<Volume> volumes = nordend::platform::volumes_from(objects);
    const std::vector<const Volume*> going =
        nordend::platform::on_same_drive(volumes, "/org/freedesktop/UDisks2/block_devices/sdb1");
    REQUIRE(going.size() == 2);
    CHECK(going[0]->name == "kinetic");
    CHECK(going[1]->name == "photos");
    CHECK(nordend::platform::on_same_drive(volumes, "/nothing").empty());
}

TEST_CASE("volumes: a drive not powered off says why, not that it is in use") {
    using nordend::platform::power_off_refusal;
    CHECK(power_off_refusal("The drive in use: Encrypted device /dev/sdb2 is unlocked") ==
          "encrypted device /dev/sdb2 is unlocked");
    CHECK(power_off_refusal("The drive in use: Device /dev/sdb2 is mounted") ==
          "device /dev/sdb2 is mounted");
    CHECK(power_off_refusal(
              "A drive that is part of the same device is in use: Device /dev/sdc1 is mounted") ==
          "device /dev/sdc1 is mounted");
    CHECK(power_off_refusal("Cannot eject drive in use: Device /dev/sr0 is mounted") ==
          "device /dev/sr0 is mounted");
    CHECK(power_off_refusal("") == "in use");
}

TEST_CASE("volumes: a disc image on a loop device is shown as a disc that ejects") {
    UdisksObject named = partition("/org/freedesktop/UDisks2/block_devices/loop0", "/",
                                   "nixos-minimal", {"/run/media/me/nixos-minimal"});
    named.loop = true;
    named.backing_file = "/home/me/Downloads/nixos.iso";
    UdisksObject unnamed = partition("/org/freedesktop/UDisks2/block_devices/loop1", "/", "");
    unnamed.loop = true;
    unnamed.backing_file = "/home/me/old disc.iso";
    // A loop device without a file behind it (cleared) is not an image.
    UdisksObject cleared = partition("/org/freedesktop/UDisks2/block_devices/loop2", "/", "x");
    cleared.loop = true;

    const std::vector<Volume> volumes = nordend::platform::volumes_from({named, unnamed, cleared});
    REQUIRE(volumes.size() == 3);
    CHECK(volumes[0].name == "nixos-minimal");
    CHECK(volumes[0].external);
    CHECK(volumes[0].image == fs::path{"/home/me/Downloads/nixos.iso"});
    CHECK(volumes[1].name == "old disc.iso");  // no label: its file's name
    CHECK(volumes[1].external);
    CHECK(volumes[2].image.empty());
    CHECK_FALSE(volumes[2].external);

    std::vector<Place> places{{.section = Place::Section::drives,
                               .label = "nixos-minimal",
                               .path = "/run/media/me/nixos-minimal",
                               .icon = "database",
                               .disk = {}}};
    places = nordend::platform::with_volumes(std::move(places), volumes);
    REQUIRE(places.size() == 3);
    CHECK(places[0].icon == "disc");
    CHECK(places[0].disk.image);
    CHECK(places[0].disk.ejectable);
    CHECK(places[1].label == "old disc.iso");
    CHECK(places[1].icon == "disc");
    CHECK_FALSE(places[1].disk.mounted);
    CHECK(places[2].icon == "database-off");
    CHECK_FALSE(places[2].disk.image);
}

namespace {

// A browser with disks of its own.
struct Fixture {
    TempDir dir;
    fs::path disk = dir.path / "media" / "kinetic";
    EventLoop loop;
    nordend::core::WorkerPool pool{loop, 2};
    nordend::fs::DirectoryWatcher watcher{loop};
    Browser browser{loop,    pool,
                    watcher, nordend::fs::MimeDatabase::load(),
                    [] {},   [](nordend::ui::CursorShape /*shape*/) {}};
    std::vector<std::string> calls;
    std::string answer;  // what the next call answers: empty, "in use", another error

    Fixture() {
        fs::create_directories(disk / "FOTOGRAFIA");
        browser.set_home_trash(dir.path / "Trash");
        browser.set_devices({
            .mount =
                [this](const std::string& volume, nordend::views::Devices::Mounted done) {
                    calls.push_back("mount " + volume);
                    loop.post([this, done = std::move(done)] {
                        done(answer.empty() ? disk : fs::path{}, answer);
                    });
                },
            .unmount =
                [this](const std::string& volume, nordend::views::Devices::Done done) {
                    calls.push_back("unmount " + volume);
                    loop.post([this, done = std::move(done)] { done(answer); });
                },
            .eject =
                [this](const std::string& volume, nordend::views::Devices::Done done) {
                    calls.push_back("eject " + volume);
                    loop.post([this, done = std::move(done)] { done(answer); });
                },
            .mount_image =
                [this](const fs::path& image, nordend::views::Devices::Mounted done) {
                    calls.push_back("mount_image " + image.filename().string());
                    loop.post([this, done = std::move(done)] {
                        done(answer.empty() ? disk : fs::path{}, answer);
                    });
                },
        });
    }

    [[nodiscard]] Place place(bool mounted) const {
        return {.section = Place::Section::drives,
                .label = "kinetic",
                .path = mounted ? disk : fs::path{},
                .icon = "usb",
                .disk = {.volume = "/dev/sdb1", .mounted = mounted, .ejectable = true}};
    }

    bool settle() {
        return run_until(loop, [this] { return !browser.loading(); });
    }

    [[nodiscard]] std::string message() { return browser.status_bar().message(); }

    [[nodiscard]] fs::path shown() { return browser.columns().focused_folder()->path(); }
};

}  // namespace

TEST_CASE("devices: a disk not mounted is mounted when chosen, then opened") {
    Fixture f;
    f.browser.open(f.dir.path);
    REQUIRE(f.settle());
    f.browser.open_place(f.place(false));
    REQUIRE(f.settle());
    CHECK(f.calls == std::vector<std::string>{"mount /dev/sdb1"});
    CHECK(f.shown() == f.disk);
    CHECK(f.message() == "“kinetic” mounted");

    f.answer = "wrong fs type";
    f.browser.mount_place(f.place(false), true);
    REQUIRE(f.settle());
    CHECK(f.message() == "“kinetic” could not be mounted: wrong fs type");
}

TEST_CASE("devices: unmounting and ejecting leave the disk first, and say how it went") {
    Fixture f;
    f.browser.open(f.disk / "FOTOGRAFIA");
    REQUIRE(f.settle());
    f.answer = "in use";
    f.browser.eject_place(f.place(true));
    REQUIRE(f.settle());
    CHECK(f.calls == std::vector<std::string>{"eject /dev/sdb1"});
    CHECK(f.shown() != f.disk / "FOTOGRAFIA");  // gone home before
    CHECK(f.message() == "“kinetic” is in use: close the files open from it");
    f.answer = "encrypted device /dev/sdb2 is unlocked";
    f.browser.eject_place(f.place(true));
    REQUIRE(f.settle());
    CHECK(f.message() == "“kinetic” could not be ejected: encrypted device /dev/sdb2 is unlocked");

    f.answer.clear();
    f.browser.eject_place(f.place(true));
    REQUIRE(f.settle());
    CHECK(f.message() == "“kinetic” can be unplugged now");

    f.browser.unmount_place(f.place(true));
    REQUIRE(f.settle());
    CHECK(f.message() == "“kinetic” unmounted");
    f.answer = "not allowed";
    f.browser.unmount_place(f.place(true));
    REQUIRE(f.settle());
    CHECK(f.message() == "“kinetic” could not be unmounted: not allowed");

    // A mounted place opens as any other, without asking udisks2.
    f.calls.clear();
    f.browser.open_place(f.place(true));
    REQUIRE(f.settle());
    CHECK(f.calls.empty());
    CHECK(f.shown() == f.disk);
}

TEST_CASE("devices: a disk whose file was being summed is asked for once more when in use") {
    Fixture f;
    std::ofstream{f.disk / "big"}.close();
    fs::resize_file(f.disk / "big", std::uint64_t{1} << 40U);
    const auto leave = [&f](auto ask, bool summing) {
        f.browser.open(f.disk);
        REQUIRE(f.settle());
        if (summing) {
            const auto folder = f.browser.columns().focused_folder();
            folder->select_name("big");
            f.browser.info_pane().start_sum(*folder);
        }
        f.calls.clear();
        f.answer = "in use";
        (f.browser.*ask)(f.place(true));
        f.loop.add_timer(100ms, 0ms, [&f] { f.answer.clear(); });
        REQUIRE(f.settle());
    };
    leave(&Browser::unmount_place, true);
    CHECK(f.calls == std::vector<std::string>{"unmount /dev/sdb1", "unmount /dev/sdb1"});
    CHECK(f.message() == "“kinetic” unmounted");
    leave(&Browser::eject_place, true);
    CHECK(f.calls == std::vector<std::string>{"eject /dev/sdb1", "eject /dev/sdb1"});
    CHECK(f.message() == "“kinetic” can be unplugged now");
    leave(&Browser::unmount_place, false);
    CHECK(f.calls == std::vector<std::string>{"unmount /dev/sdb1"});
    CHECK(f.message() == "“kinetic” is in use: close the files open from it");
}

TEST_CASE("devices: Enter on an .iso mounts it and opens it; other files are opened as ever") {
    Fixture f;
    const fs::path files = f.dir.path / "files";
    fs::create_directories(files);
    for (const char* name : {"nixos.iso", "notes.txt"}) {
        std::ofstream{files / name} << "some bytes\n";
    }
    std::vector<std::string> opened;
    f.browser.set_open_handler(
        [&opened](const fs::path& /*directory*/, const std::vector<nordend::fs::Entry>& entries) {
            for (const nordend::fs::Entry& entry : entries) {
                opened.push_back(entry.name);
            }
        });
    const auto press = [&f](xkb_keysym_t keysym) {
        nordend::ui::KeyEvent event;
        event.keysym = keysym;
        f.browser.key(event, Browser::Clock::now());
        REQUIRE(f.settle());
    };
    const auto enter_on = [&f, &files, &press](const std::string& name) {
        f.browser.go_to(files, name);
        REQUIRE(f.settle());
        press(XKB_KEY_Return);
    };

    enter_on("nixos.iso");
    CHECK(f.calls == std::vector<std::string>{"mount_image nixos.iso"});
    CHECK(opened.empty());
    CHECK(f.shown() == f.disk);
    CHECK(f.message() == "“nixos.iso” mounted, read-only");

    f.calls.clear();
    f.answer = "not allowed";
    enter_on("nixos.iso");
    CHECK(f.calls == std::vector<std::string>{"mount_image nixos.iso"});
    CHECK(f.shown() == files);
    CHECK(f.message() == "“nixos.iso” could not be mounted: not allowed");

    f.calls.clear();
    press(XKB_KEY_Down);  // notes.txt, after the image
    press(XKB_KEY_Return);
    CHECK(f.calls.empty());
    CHECK(opened == std::vector<std::string>{"notes.txt"});

    // Ejecting an image says it is unmounted: there is nothing to unplug.
    f.answer.clear();
    Place image = f.place(true);
    image.label = "nixos-minimal";
    image.disk.image = true;
    f.browser.eject_place(image);
    REQUIRE(f.settle());
    CHECK(f.message() == "“nixos-minimal” unmounted");

    CHECK(nordend::views::is_disc_image("application/vnd.efi.iso"));
    CHECK(nordend::views::is_disc_image("application/x-cd-image"));
    CHECK_FALSE(nordend::views::is_disc_image("application/vnd.efi.img"));
}

TEST_CASE("devices: udisks2 on the real system bus lists the disks (reads only)") {
    EventLoop loop;
    int changes = 0;
    nordend::platform::Udisks udisks{loop, [&changes] { ++changes; }};
    if (!udisks.available()) {
        MESSAGE("no system bus or udisks2: skipped");
        return;
    }
    // The first answer comes back through the loop; a machine without any disk worth showing
    // never changes, which is fine too.
    run_until(loop, [&] { return changes > 0; }, 2s);
    for (const Volume& volume : udisks.volumes()) {
        CHECK_FALSE(volume.object.empty());
        CHECK_FALSE(volume.name.empty());
        const std::string external = volume.external ? " (external)" : "";
        const std::string where =
            volume.mount_point ? " at " + volume.mount_point->string() : std::string{};
        MESSAGE(volume.name << " " << volume.device << external << where);
    }
}

TEST_CASE("devices: unmount, lock and eject are refused while a transfer uses the disk") {
    Fixture f;
    const fs::path src = f.disk / "src";
    const fs::path dst = f.disk / "dst";
    const fs::path other = f.dir.path / "other";
    fs::create_directories(src);
    fs::create_directories(dst);
    fs::create_directories(other);
    std::ofstream{src / "a.txt"} << "from src";
    std::ofstream{dst / "a.txt"} << "in dst";

    nordend::views::Devices devices{
        .mount = {},
        .unmount =
            [&f](const std::string& volume, nordend::views::Devices::Done done) {
                f.calls.push_back("unmount " + volume);
                f.loop.post([done = std::move(done)] { done({}); });
            },
        .eject =
            [&f](const std::string& volume, nordend::views::Devices::Done done) {
                f.calls.push_back("eject " + volume);
                f.loop.post([done = std::move(done)] { done({}); });
            },
        .mount_image = {},
        .unlock = {},
        .lock =
            [&f](const std::string& volume, nordend::views::Devices::Done done) {
                f.calls.push_back("lock " + volume);
                f.loop.post([done = std::move(done)] { done({}); });
            },
    };
    f.browser.set_devices(std::move(devices));

    Place mounted = f.place(true);
    mounted.disk.encrypted = "/dev/sdc1";
    Place unrelated{.section = Place::Section::drives,
                    .label = "other",
                    .path = other,
                    .icon = "usb",
                    .disk = {.volume = "/dev/sdd1", .mounted = true, .ejectable = true}};
    f.browser.set_places({mounted, unrelated});

    // Start a copy inside the disk that pauses on the conflict card.
    f.browser.go_to(src, "a.txt");
    REQUIRE(f.settle());
    f.browser.take_selection(false);
    f.browser.open(dst);
    REQUIRE(f.settle());
    f.browser.paste();
    REQUIRE(run_until(f.loop, [&f] { return f.browser.conflict_dialog().is_open(); }));
    REQUIRE(f.browser.transfers_pending() == 1);

    // Active transfer: unmount, lock and eject all refuse and leave the tab on the disk.
    f.browser.unmount_place(mounted);
    CHECK(f.calls.empty());
    CHECK(f.shown() == dst);
    CHECK_FALSE(f.message().empty());

    f.browser.lock_place(mounted);
    CHECK(f.calls.empty());
    CHECK(f.shown() == dst);

    f.browser.eject_place(mounted);
    CHECK(f.calls.empty());
    CHECK(f.shown() == dst);

    // Paused transfer: still refused.
    f.browser.toggle_pause_transfer();
    f.browser.unmount_place(mounted);
    CHECK(f.calls.empty());
    CHECK(f.shown() == dst);
    f.browser.toggle_pause_transfer();

    // The same disk mounted at a second folder: unmounting takes the whole volume.
    Place second = mounted;
    second.path = f.dir.path / "second";
    second.disk.encrypted.clear();
    f.browser.set_places({mounted, second, unrelated});
    f.browser.unmount_place(second);
    CHECK(f.calls.empty());
    CHECK(f.shown() == dst);

    // Another disk not used by the transfer still unmounts normally.
    f.browser.unmount_place(unrelated);
    REQUIRE(run_until(f.loop, [&f] { return !f.calls.empty(); }));
    CHECK(f.calls == std::vector<std::string>{"unmount /dev/sdd1"});

    // Once the transfer stops, the disk can be unmounted again.
    f.calls.clear();
    f.browser.cancel_transfer();
    REQUIRE(run_until(f.loop, [&f] { return f.browser.transfers_pending() == 0; }));
    f.browser.unmount_place(mounted);
    REQUIRE(run_until(f.loop, [&f] { return !f.calls.empty(); }));
    CHECK(f.calls == std::vector<std::string>{"unmount /dev/sdb1"});

    // A tab under either folder leaves the disk.
    f.calls.clear();
    f.browser.open(dst);
    REQUIRE(f.settle());
    REQUIRE(f.shown() == dst);
    f.browser.unmount_place(second);
    CHECK(f.shown() != dst);
    REQUIRE(run_until(f.loop, [&f] { return !f.calls.empty(); }));
    CHECK(f.calls == std::vector<std::string>{"unmount /dev/sdb1"});

    // Multi-partition drive: ejecting partition 1 is refused while a transfer uses partition 2.
    f.calls.clear();
    const fs::path part2 = f.dir.path / "media" / "part2";
    fs::create_directories(part2 / "src");
    fs::create_directories(part2 / "dst");
    std::ofstream{part2 / "src" / "a.txt"} << "from part2";
    std::ofstream{part2 / "dst" / "a.txt"} << "in part2";
    Place p1 = f.place(true);
    p1.disk.drive = "/org/freedesktop/UDisks2/drives/stick";
    Place p2{.section = Place::Section::drives,
             .label = "part2",
             .path = part2,
             .icon = "usb",
             .disk = {.volume = "/dev/sdb2",
                      .mounted = true,
                      .ejectable = true,
                      .drive = "/org/freedesktop/UDisks2/drives/stick"}};
    f.browser.set_places({p1, p2});
    f.browser.go_to(part2 / "src", "a.txt");
    REQUIRE(f.settle());
    f.browser.take_selection(false);
    f.browser.open(part2 / "dst");
    REQUIRE(f.settle());
    f.browser.paste();
    REQUIRE(run_until(f.loop, [&f] { return f.browser.conflict_dialog().is_open(); }));
    f.browser.eject_place(p1);
    CHECK(f.calls.empty());
    CHECK(f.shown() == part2 / "dst");
    f.browser.cancel_transfer();
    REQUIRE(run_until(f.loop, [&f] { return f.browser.transfers_pending() == 0; }));
}

TEST_CASE("devices: unmount and eject are refused when a disk sits under the transfer's names") {
    Fixture f;
    const fs::path media = f.dir.path / "parent";
    const fs::path usb_mount = media / "USB";
    const fs::path backup = f.dir.path / "backup";
    const fs::path other_disk = f.dir.path / "other";
    fs::create_directories(usb_mount);
    fs::create_directories(backup / "USB");
    fs::create_directories(other_disk);
    std::ofstream{usb_mount / "film.mkv"} << "movie";
    std::ofstream{media / "other.txt"} << "outside usb";
    std::ofstream{backup / "film.mkv"} << "existing movie";
    std::ofstream{backup / "other.txt"} << "existing other";

    nordend::views::Devices devices{
        .mount = {},
        .unmount =
            [&f](const std::string& volume, nordend::views::Devices::Done done) {
                f.calls.push_back("unmount " + volume);
                f.loop.post([done = std::move(done)] { done({}); });
            },
        .eject =
            [&f](const std::string& volume, nordend::views::Devices::Done done) {
                f.calls.push_back("eject " + volume);
                f.loop.post([done = std::move(done)] { done({}); });
            },
        .mount_image = {},
        .unlock = {},
        .lock = {},
    };
    f.browser.set_devices(std::move(devices));

    Place usb{.section = Place::Section::drives,
              .label = "USB",
              .path = usb_mount,
              .icon = "usb",
              .disk = {.volume = "/dev/sdb1", .mounted = true, .ejectable = true}};
    Place unrelated{.section = Place::Section::drives,
                    .label = "other",
                    .path = other_disk,
                    .icon = "usb",
                    .disk = {.volume = "/dev/sdd1", .mounted = true, .ejectable = true}};
    f.browser.set_places({usb, unrelated});

    // Copying the mount directory itself from its parent blocks unmount and eject.
    f.browser.go_to(media, "USB");
    REQUIRE(f.settle());
    f.browser.take_selection(false);
    f.browser.open(backup);
    REQUIRE(f.settle());
    f.browser.paste();
    REQUIRE(run_until(f.loop, [&f] { return f.browser.conflict_dialog().is_open(); }));

    f.browser.unmount_place(usb);
    CHECK(f.calls.empty());
    f.browser.eject_place(usb);
    CHECK(f.calls.empty());
    f.browser.unmount_place(unrelated);
    REQUIRE(run_until(f.loop, [&f] { return !f.calls.empty(); }));
    CHECK(f.calls == std::vector<std::string>{"unmount /dev/sdd1"});

    f.calls.clear();
    f.browser.cancel_transfer();
    REQUIRE(run_until(f.loop, [&f] { return f.browser.transfers_pending() == 0; }));

    // Copying a nested search result ("USB/film.mkv") from the parent also blocks USB.
    f.browser.open(nordend::fs::search_path(media, "film.mkv"));
    REQUIRE(f.settle());
    f.browser.columns().focused_folder()->select_name("USB/film.mkv");
    f.browser.take_selection(false);
    f.browser.open(backup);
    REQUIRE(f.settle());
    f.browser.paste();
    REQUIRE(run_until(f.loop, [&f] { return f.browser.conflict_dialog().is_open(); }));

    f.browser.unmount_place(usb);
    CHECK(f.calls.empty());
    f.browser.eject_place(usb);
    CHECK(f.calls.empty());
    f.browser.cancel_transfer();
    REQUIRE(run_until(f.loop, [&f] { return f.browser.transfers_pending() == 0; }));

    // An unrelated entry in the same parent folder does not block USB.
    f.browser.go_to(media, "other.txt");
    REQUIRE(f.settle());
    f.browser.take_selection(false);
    f.browser.open(backup);
    REQUIRE(f.settle());
    f.browser.paste();
    REQUIRE(run_until(f.loop, [&f] { return f.browser.conflict_dialog().is_open(); }));

    f.browser.unmount_place(usb);
    REQUIRE(run_until(f.loop, [&f] { return !f.calls.empty(); }));
    CHECK(f.calls == std::vector<std::string>{"unmount /dev/sdb1"});

    f.browser.cancel_transfer();
    REQUIRE(run_until(f.loop, [&f] { return f.browser.transfers_pending() == 0; }));
}

TEST_CASE("devices: trashing on another disk does not block unmounting the home disk") {
    Fixture f;
    const fs::path home_disk = f.dir.path / "home_disk";
    const fs::path home_trash = home_disk / ".local" / "share" / "Trash";
    const fs::path usb = f.dir.path / "usb";
    const fs::path src = f.dir.path / "src";
    const fs::path dst = f.dir.path / "dst";
    fs::create_directories(home_trash);
    fs::create_directories(usb);
    fs::create_directories(src);
    fs::create_directories(dst);
    std::ofstream{usb / "clip.txt"} << "on usb";
    std::ofstream{src / "a.txt"} << "new";
    std::ofstream{dst / "a.txt"} << "existing";

    f.browser.set_home_trash(home_trash);
    nordend::views::Devices devices{
        .mount = {},
        .unmount =
            [&f](const std::string& volume, nordend::views::Devices::Done done) {
                f.calls.push_back("unmount " + volume);
                f.loop.post([done = std::move(done)] { done({}); });
            },
        .eject = {},
        .mount_image = {},
        .unlock = {},
        .lock = {},
    };
    f.browser.set_devices(std::move(devices));

    Place home_place{.section = Place::Section::drives,
                     .label = "HomeDisk",
                     .path = home_disk,
                     .icon = "usb",
                     .disk = {.volume = "/dev/sda1", .mounted = true}};
    Place usb_place{.section = Place::Section::drives,
                    .label = "USB",
                    .path = usb,
                    .icon = "usb",
                    .disk = {.volume = "/dev/sdb1", .mounted = true}};
    f.browser.set_places({home_place, usb_place});

    // Hold the transfer queue on a conflict card, then queue a Trash operation from usb.
    f.browser.go_to(src, "a.txt");
    REQUIRE(f.settle());
    f.browser.take_selection(false);
    f.browser.open(dst);
    REQUIRE(f.settle());
    f.browser.paste();
    REQUIRE(run_until(f.loop, [&f] { return f.browser.conflict_dialog().is_open(); }));

    // Not settle(): the held transfer counts as loading.
    f.browser.go_to(usb, "clip.txt");
    REQUIRE(run_until(f.loop, [&] {
        const auto folder = f.browser.columns().focused_folder();
        return folder->path() == usb && folder->cursor().has_value();
    }));
    f.browser.trash();
    REQUIRE(f.browser.transfers_pending() == 2);

    // The usb drive is busy because it is the trash source, while home_disk is not blocked.
    f.browser.unmount_place(usb_place);
    CHECK(f.calls.empty());
    f.browser.unmount_place(home_place);
    REQUIRE(run_until(f.loop, [&f] { return !f.calls.empty(); }));
    CHECK(f.calls == std::vector<std::string>{"unmount /dev/sda1"});

    f.browser.cancel_transfer();
    REQUIRE(run_until(f.loop, [&f] { return f.browser.transfers_pending() == 0; }));
}
