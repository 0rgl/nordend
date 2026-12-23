// Encrypted disks, with a fake udisks2 on a private bus.

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <unistd.h>
#include <utility>
#include <vector>
#include <xkbcommon/xkbcommon-keysyms.h>

#include <doctest/doctest.h>

#include "nordend/core/event_loop.hpp"
#include "nordend/core/secret.hpp"
#include "nordend/core/worker_pool.hpp"
#include "nordend/fs/directory_watcher.hpp"
#include "nordend/fs/mime.hpp"
#include "nordend/fs/places.hpp"
#include "nordend/platform/dbus/address.hpp"
#include "nordend/platform/dbus/connection.hpp"
#include "nordend/platform/dbus/message.hpp"
#include "nordend/platform/dbus/reader.hpp"
#include "nordend/platform/dbus/run_until.hpp"
#include "nordend/platform/dbus/writer.hpp"
#include "nordend/platform/dbus_loop.hpp"
#include "nordend/platform/udisks.hpp"
#include "nordend/platform/volumes.hpp"
#include "nordend/views/browser.hpp"
#include "nordend/views/passphrase_card.hpp"
#include "private_bus.hpp"
#include "temp_dir.hpp"

using namespace std::chrono_literals;
namespace dbus = nordend::platform::dbus;
namespace fs = std::filesystem;
using nordend::core::EventLoop;
using nordend::core::Secret;
using nordend::fs::Place;
using nordend::platform::Udisks;
using nordend::platform::UdisksObject;
using nordend::platform::Volume;
using nordend::test::PrivateBus;
using nordend::test::TempDir;
using nordend::views::Browser;
using nordend::views::PassphraseCard;

namespace {

constexpr std::string_view kDrivePath = "/org/freedesktop/UDisks2/drives/stick";
constexpr std::string_view kLuksPath = "/org/freedesktop/UDisks2/block_devices/sdc1";
constexpr std::string_view kClearPath = "/org/freedesktop/UDisks2/block_devices/dm_2d0";

bool run_until(EventLoop& loop, const std::function<bool()>& done,
               std::chrono::milliseconds limit = 5s) {
    const auto poll = loop.add_timer(1ms, 1ms, [&] {
        if (done()) {
            loop.quit(0);
        }
    });
    const auto watchdog = loop.add_timer(limit, 0ms, [&loop] { loop.quit(1); });
    loop.run();
    loop.remove(poll);
    loop.remove(watchdog);
    return done();
}

nordend::ui::KeyEvent press(xkb_keysym_t keysym, std::string text = {},
                            nordend::ui::Modifiers modifiers = {}) {
    nordend::ui::KeyEvent event;
    event.keysym = keysym;
    event.text = std::move(text);
    event.modifiers = modifiers;
    return event;
}

UdisksObject stick() {
    UdisksObject object;
    object.path = kDrivePath;
    object.drive_interface = true;
    object.connection_bus = "usb";
    object.can_power_off = true;
    return object;
}

UdisksObject luks(std::string path = std::string{kLuksPath}) {
    UdisksObject object;
    object.path = std::move(path);
    object.block = true;
    object.id_usage = "crypto";
    object.id_type = "crypto_LUKS";
    object.id_uuid = "luks-uuid";
    object.drive = kDrivePath;
    object.size = 64'000'000'000;
    return object;
}

UdisksObject cleartext(std::string backing = std::string{kLuksPath}) {
    UdisksObject object;
    object.path = kClearPath;
    object.block = true;
    object.filesystem = true;
    object.id_usage = "filesystem";
    object.id_label = "backup";
    object.id_uuid = "ext4-uuid";
    object.drive = "/";
    object.hint_system = true;
    object.crypto_backing_device = std::move(backing);
    return object;
}

}  // namespace

TEST_CASE("secret: characters go one by one, and nothing is left of them") {
    Secret secret;
    CHECK(secret.empty());
    CHECK(secret.append("zażółć"));
    CHECK(secret.append("🔑"));
    CHECK(secret.characters() == 7);
    const char* const memory = secret.view().data();
    secret.erase_last_character();
    CHECK(secret.view() == "zażółć");
    secret.erase_last_character();
    CHECK(secret.view() == "zażół");
    CHECK(secret.append(std::string(Secret::kMaxBytes - secret.view().size(), 'x')));
    CHECK_FALSE(secret.append("y"));
    CHECK(secret.view().size() == Secret::kMaxBytes);
    CHECK(secret.view().data() == memory);  // never moved
    secret.clear();
    CHECK(secret.empty());
    CHECK(std::ranges::all_of(std::span{memory, Secret::kMaxBytes},
                              [](char byte) { return byte == '\0'; }));
    secret.erase_last_character();
    CHECK(secret.empty());
}

TEST_CASE("volumes: a locked LUKS volume is shown until its file system takes its place") {
    std::vector<Volume> volumes = nordend::platform::volumes_from({stick(), luks()});
    REQUIRE(volumes.size() == 1);
    CHECK(volumes[0].locked);
    CHECK(volumes[0].external);
    CHECK(volumes[0].name == "64 GB Volume");
    CHECK(volumes[0].encrypted.empty());

    std::vector<Place> places = nordend::platform::with_volumes({}, volumes);
    REQUIRE(places.size() == 1);
    CHECK(places[0].icon == "lock");
    CHECK(places[0].disk.locked);
    CHECK_FALSE(places[0].disk.mounted);
    CHECK(places[0].disk.ejectable);

    // Unlocked: on the drive of its LUKS partition.
    volumes = nordend::platform::volumes_from({stick(), luks(), cleartext()});
    REQUIRE(volumes.size() == 1);
    CHECK(volumes[0].object == kClearPath);
    CHECK_FALSE(volumes[0].locked);
    CHECK(volumes[0].external);
    CHECK(volumes[0].drive == kDrivePath);
    CHECK(volumes[0].encrypted == kLuksPath);
    places = nordend::platform::with_volumes({}, volumes);
    REQUIRE(places.size() == 1);
    CHECK(places[0].icon == "usb");
    CHECK(places[0].disk.encrypted == kLuksPath);

    UdisksObject mounted = cleartext();
    mounted.mount_points = {"/run/media/me/backup"};
    volumes = nordend::platform::volumes_from({stick(), luks(), mounted});
    places = nordend::platform::with_volumes({{.section = Place::Section::drives,
                                               .label = "backup",
                                               .path = "/run/media/me/backup",
                                               .icon = "database"}},
                                             volumes);
    REQUIRE(places.size() == 1);
    CHECK(places[0].disk.mounted);
    CHECK(places[0].disk.encrypted == kLuksPath);
}

TEST_CASE("volumes: only LUKS is offered, and only where a file system would be") {
    for (const std::string_view type : {"BitLocker", "crypto_TCRYPT", "crypto_unknown", ""}) {
        UdisksObject other = luks();
        other.id_type = type;
        CHECK_MESSAGE(nordend::platform::volumes_from({stick(), other}).empty(), type);
    }
    UdisksObject ignored = luks();
    ignored.hint_ignore = true;
    CHECK(nordend::platform::volumes_from({stick(), ignored}).empty());

    UdisksObject internal = luks();
    internal.hint_system = true;
    internal.drive = "/";
    CHECK(nordend::platform::volumes_from({internal}).empty());
}

TEST_CASE("volumes: an unlocked LUKS volume without a file system can still be locked") {
    UdisksObject lvm = cleartext();
    lvm.filesystem = false;
    lvm.id_usage = "raid";
    const std::vector<Volume> volumes = nordend::platform::volumes_from({stick(), luks(), lvm});
    REQUIRE(volumes.size() == 1);
    CHECK_FALSE(volumes[0].locked);
    CHECK(volumes[0].object == kLuksPath);
    CHECK(volumes[0].encrypted == kLuksPath);
    CHECK(volumes[0].external);
    const std::vector<Place> places = nordend::platform::with_volumes({}, volumes);
    REQUIRE(places.size() == 1);
    CHECK(places[0].icon == "usb");
    CHECK(places[0].disk.ejectable);

    UdisksObject internal = luks();
    internal.hint_system = true;
    internal.drive = "/";
    CHECK(nordend::platform::volumes_from({internal, lvm}).empty());
}

TEST_CASE("volumes: what is unlocked on a drive is locked before it is powered off") {
    const std::string second = "/org/freedesktop/UDisks2/block_devices/sdc2";
    const std::string third = "/org/freedesktop/UDisks2/block_devices/sdc3";
    UdisksObject lvm = cleartext(second);
    lvm.path += '1';
    lvm.id_usage = "raid";
    const std::vector<UdisksObject> objects{stick(),     luks(),      luks(second),
                                            luks(third), cleartext(), lvm};
    const std::vector<Volume> volumes = nordend::platform::volumes_from(objects);
    REQUIRE(volumes.size() == 3);
    const std::vector<std::string> expected{std::string{kLuksPath}, second};
    for (const Volume& volume : volumes) {
        CHECK(nordend::platform::unlocked_on_drive(objects, volume) == expected);
    }
}

namespace {

struct Card {
    std::vector<std::string> submitted;
    int cancelled{0};
    PassphraseCard card{{.redraw = [] {},
                         .submit = [this](std::string_view text) { submitted.emplace_back(text); },
                         .cancel = [this] { ++cancelled; }}};

    void type(std::string_view text) {
        for (const char character : text) {
            card.key(press(XKB_KEY_a, std::string{character}));
        }
    }
};

}  // namespace

TEST_CASE("passphrase card: Enter hands the passphrase over once; a wrong one can be tried again") {
    Card c;
    CHECK_FALSE(c.card.key(press(XKB_KEY_Return)));
    c.card.open("backup");
    CHECK(c.card.title() == "Unlock “backup”");
    CHECK(c.card.key(press(XKB_KEY_Return)));
    CHECK(c.submitted.empty());

    c.type("secrett");
    CHECK(c.card.key(press(XKB_KEY_BackSpace)));
    CHECK(c.card.typed() == 6);
    CHECK(c.card.key(press(XKB_KEY_Return)));
    CHECK(c.submitted == std::vector<std::string>{"secret"});
    CHECK(c.card.is_busy());
    CHECK(c.card.typed() == 0);  // gone once handed over
    c.type("x");                 // not while it is being unlocked
    CHECK(c.card.key(press(XKB_KEY_Return)));
    CHECK(c.submitted.size() == 1);
    CHECK(c.card.typed() == 0);

    c.card.fail("Wrong passphrase");
    CHECK(c.card.is_open());
    CHECK_FALSE(c.card.is_busy());
    CHECK(c.card.problem() == "Wrong passphrase");
    c.type("a");
    CHECK(c.card.problem().empty());
    CHECK(c.card.key(press(XKB_KEY_KP_Enter)));
    CHECK(c.submitted.size() == 2);

    CHECK(c.card.key(press(XKB_KEY_Escape)));
    CHECK_FALSE(c.card.is_open());
    CHECK(c.cancelled == 1);
    c.card.fail("too late");
    CHECK_FALSE(c.card.is_open());
}

TEST_CASE("passphrase card: shortcuts type nothing, and nothing typed survives closing") {
    Card c;
    c.card.open("backup");
    c.type("abc");
    for (const xkb_keysym_t keysym :
         std::to_array<xkb_keysym_t>({XKB_KEY_v, XKB_KEY_c, XKB_KEY_x, XKB_KEY_z, XKB_KEY_a})) {
        CHECK(c.card.key(press(keysym, {}, {.ctrl = true})));
        CHECK(c.card.typed() == 3);
    }
    CHECK(c.card.key(press(XKB_KEY_BackSpace, {}, {.ctrl = true})));
    CHECK(c.card.typed() == 0);
    c.type("abc");
    c.card.close();
    CHECK(c.card.typed() == 0);
    CHECK(c.cancelled == 0);
    c.card.open("other");
    CHECK(c.card.typed() == 0);
    // A held Enter does not submit.
    c.type("a");
    nordend::ui::KeyEvent held = press(XKB_KEY_Return);
    held.repeat = true;
    CHECK(c.card.key(held));
    CHECK(c.submitted.empty());
}

namespace {

struct Fixture {
    TempDir dir;
    fs::path disk = dir.path / "media" / "backup";
    EventLoop loop;
    nordend::core::WorkerPool pool{loop, 2};
    nordend::fs::DirectoryWatcher watcher{loop};
    Browser browser{loop,    pool,
                    watcher, nordend::fs::MimeDatabase::load(),
                    [] {},   [](nordend::ui::CursorShape /*shape*/) {}};
    std::vector<std::string> calls;
    std::string mount_answer;
    std::string lock_answer;
    std::vector<nordend::views::Devices::Unlocked> unlocks;

    Fixture() {
        fs::create_directories(disk);
        browser.set_home_trash(dir.path / "Trash");
        browser.set_devices(devices());
        browser.open(dir.path);
        settle();
        browser.set_places({locked()});
    }

    nordend::views::Devices devices() {
        return {
            .mount =
                [this](const std::string& volume, const nordend::views::Devices::Mounted& done) {
                    calls.push_back("mount " + volume);
                    done(mount_answer.empty() ? disk : fs::path{}, mount_answer);
                },
            .unmount = {},
            .eject = {},
            .mount_image = {},
            .unlock =
                [this](const std::string& volume, std::string_view passphrase,
                       nordend::views::Devices::Unlocked done) {
                    calls.push_back("unlock " + volume + " " + std::string{passphrase});
                    unlocks.push_back(std::move(done));
                },
            .lock =
                [this](const std::string& volume, const nordend::views::Devices::Done& done) {
                    calls.push_back("lock " + volume);
                    done(lock_answer);
                },
        };
    }

    static Place locked() {
        return {.section = Place::Section::drives,
                .label = "backup",
                .path = {},
                .icon = "lock",
                .disk = {.volume = "sdc1", .mounted = false, .ejectable = true, .locked = true}};
    }

    [[nodiscard]] Place unlocked() const {
        return {.section = Place::Section::drives,
                .label = "backup",
                .path = disk,
                .icon = "usb",
                .disk = {.volume = "dm0", .ejectable = true, .encrypted = "sdc1"}};
    }

    void settle() {
        run_until(loop, [this] { return !browser.loading(); });
    }

    void key(const nordend::ui::KeyEvent& event) { browser.key(event, Browser::Clock::now()); }

    void enter(std::string_view passphrase) {
        for (const char character : passphrase) {
            key(press(XKB_KEY_a, std::string{character}));
        }
        key(press(XKB_KEY_Return));
    }

    void answer(const std::string& volume, const std::string& error) {
        REQUIRE_FALSE(unlocks.empty());
        const nordend::views::Devices::Unlocked done = std::move(unlocks.front());
        unlocks.erase(unlocks.begin());
        done(volume, error);
    }

    [[nodiscard]] const PassphraseCard& card() const { return browser.passphrase_card(); }

    [[nodiscard]] std::string message() { return browser.status_bar().message(); }
};

}  // namespace

TEST_CASE("encrypted disks: opening one asks for its passphrase, then mounts and opens it") {
    Fixture f;
    f.browser.open_place(Fixture::locked());
    REQUIRE(f.card().is_open());
    CHECK(f.calls.empty());

    f.enter("wrong");
    f.answer({}, "wrong passphrase");
    CHECK(f.card().is_open());
    CHECK(f.card().problem() == "Wrong passphrase");
    f.enter("right");
    f.answer("dm0", {});
    CHECK_FALSE(f.card().is_open());
    f.settle();
    CHECK(f.calls ==
          std::vector<std::string>{"unlock sdc1 wrong", "unlock sdc1 right", "mount dm0"});
    CHECK(f.browser.columns().focused_folder()->path() == f.disk);
    CHECK(f.message() == "“backup” mounted");
}

TEST_CASE("encrypted disks: one that cannot be mounted is locked again") {
    Fixture f;
    f.mount_answer = "no file system Nordend can open";
    f.browser.open_place(Fixture::locked());
    f.enter("right");
    f.answer("dm0", {});
    f.settle();
    CHECK(f.calls == std::vector<std::string>{"unlock sdc1 right", "mount dm0", "lock sdc1"});
    CHECK(f.message() == "“backup” could not be mounted: no file system Nordend can open");
}

TEST_CASE("encrypted disks: Escape while one is being unlocked leaves it locked") {
    Fixture f;
    f.browser.open_place(Fixture::locked());
    f.enter("right");
    f.key(press(XKB_KEY_Escape));
    CHECK_FALSE(f.card().is_open());
    f.browser.open_place(Fixture::locked());
    CHECK_FALSE(f.card().is_open());
    CHECK(f.message() == "“backup” is still being unlocked or locked");
    f.answer("dm0", {});
    CHECK(f.calls == std::vector<std::string>{"unlock sdc1 right", "lock sdc1"});
    f.browser.open_place(Fixture::locked());
    CHECK(f.card().is_open());

    f.enter("wrong");
    f.key(press(XKB_KEY_Escape));
    f.answer({}, "wrong passphrase");
    CHECK(f.calls.size() == 3);

    f.browser.open_place(Fixture::locked());
    f.enter("right");
    f.key(press(XKB_KEY_Escape));
    f.lock_answer = "in use";
    f.answer("dm0", {});
    CHECK(f.message() == "“backup” is still unlocked: in use");
}

TEST_CASE("encrypted disks: a disk that may be mounted all the same is not locked again") {
    for (const char* const error : {"call timed out", "already mounted"}) {
        Fixture f;
        f.mount_answer = error;
        f.browser.open_place(Fixture::locked());
        f.enter("right");
        f.answer("dm0", {});
        f.settle();
        CHECK(f.calls == std::vector<std::string>{"unlock sdc1 right", "mount dm0"});
    }
}

TEST_CASE("encrypted disks: one without a file system says so and offers Lock") {
    Fixture f;
    Place place = f.unlocked();
    place.path.clear();
    place.disk.mounted = false;
    place.disk.volume = "sdc1";
    f.browser.open_place(place);
    CHECK(f.calls.empty());
    CHECK_FALSE(f.card().is_open());
    CHECK(f.message() == "“backup” is unlocked, but has no file system to open");
    f.browser.place_menu(place, 10.0F, 10.0F);
    for (const nordend::views::MenuItem& item : f.browser.context_menu().items()) {
        if (item.id == "mount" || item.id == "unmount") {
            CHECK_FALSE(item.enabled);
        } else if (item.id == "lock" || item.id == "eject") {
            CHECK(item.enabled);
        }
    }
}

TEST_CASE("encrypted disks: quitting waits for a disk being unlocked, then leaves it locked") {
    Fixture f;
    int quits = 0;
    f.browser.set_quit_handler([&quits] { ++quits; });
    f.browser.open_place(Fixture::locked());
    f.enter("right");
    f.browser.request_quit();
    CHECK(quits == 0);
    REQUIRE(f.browser.quit_dialog().is_open());
    CHECK(f.browser.quit_dialog().title() == "Quit while a disk is being unlocked or locked?");
    f.answer("dm0", {});
    CHECK(f.calls == std::vector<std::string>{"unlock sdc1 right", "lock sdc1"});
    CHECK(quits == 1);
    CHECK_FALSE(f.card().is_open());

    // Or at once, when asked to.
    f.browser.open_place(Fixture::locked());
    f.enter("right");
    f.browser.request_quit();
    f.browser.quit_dialog().confirm();
    CHECK(quits == 2);
}

TEST_CASE("encrypted disks: quitting stops when the disk cannot be locked") {
    Fixture f;
    int quits = 0;
    f.browser.set_quit_handler([&quits] { ++quits; });
    f.browser.open_place(Fixture::locked());
    f.enter("right");
    f.browser.request_quit();
    f.lock_answer = "in use";
    f.answer("dm0", {});
    CHECK(quits == 0);
    CHECK_FALSE(f.browser.quit_dialog().is_open());
    CHECK(f.message() == "“backup” is still unlocked: in use");
    f.browser.request_quit();
    CHECK(quits == 1);
}

TEST_CASE("encrypted disks: quitting while one is being mounted unmounts and locks it") {
    Fixture f;
    int quits = 0;
    nordend::views::Devices::Mounted mounted;
    nordend::views::Devices devices = f.devices();
    devices.mount = [&mounted](const std::string& /*volume*/,
                               nordend::views::Devices::Mounted done) {
        mounted = std::move(done);
    };
    devices.unmount = [&f](const std::string& volume, const nordend::views::Devices::Done& done) {
        f.calls.push_back("unmount " + volume);
        done({});
    };
    f.browser.set_devices(std::move(devices));
    f.browser.set_quit_handler([&quits] { ++quits; });
    f.browser.open_place(Fixture::locked());
    f.enter("right");
    f.answer("dm0", {});
    f.browser.request_quit();
    REQUIRE(f.browser.quit_dialog().is_open());
    mounted(f.disk, {});
    CHECK(f.calls == std::vector<std::string>{"unlock sdc1 right", "unmount dm0", "lock sdc1"});
    CHECK(quits == 1);
}

TEST_CASE("encrypted disks: quitting waits for Lock and Eject") {
    Fixture f;
    int quits = 0;
    std::vector<nordend::views::Devices::Done> waiting;
    const auto wait = [&waiting](const std::string& /*volume*/,
                                 nordend::views::Devices::Done done) {
        waiting.push_back(std::move(done));
    };
    nordend::views::Devices devices = f.devices();
    devices.lock = wait;
    devices.eject = wait;
    f.browser.set_devices(std::move(devices));
    f.browser.set_quit_handler([&quits] { ++quits; });
    f.browser.set_places({f.unlocked()});
    for (const bool eject : {false, true}) {
        CAPTURE(eject);
        for (const std::string error : {"in use", ""}) {
            const int before = quits;
            eject ? f.browser.eject_place(f.unlocked()) : f.browser.lock_place(f.unlocked());
            f.browser.request_quit();
            CHECK(quits == before);
            REQUIRE(f.browser.quit_dialog().is_open());
            REQUIRE(waiting.size() == 1);
            const nordend::views::Devices::Done done = std::move(waiting.front());
            waiting.clear();
            done(error);
            CHECK_FALSE(f.browser.quit_dialog().is_open());
            CHECK(quits == before + (error.empty() ? 1 : 0));
        }
    }
}

TEST_CASE("encrypted disks: a cancelled unlock without an answer is not forgotten silently") {
    Fixture f;
    f.browser.open_place(Fixture::locked());
    f.enter("right");
    f.key(press(XKB_KEY_Escape));
    f.answer({}, "call timed out");
    CHECK(f.message() == "“backup” may be unlocked: udisks2 did not answer");
}

TEST_CASE("encrypted disks: the card outlives its disk, and takes what is still typed") {
    Fixture f;
    f.browser.open_place(Fixture::locked());
    f.key(press(XKB_KEY_a, "a"));
    CHECK(f.card().typed() == 1);
    f.browser.set_places({Fixture::locked()});  // something else changed
    CHECK(f.card().is_open());
    f.browser.set_places({});
    CHECK(f.card().is_open());
    CHECK(f.card().typed() == 0);
    CHECK(f.card().problem() == "This disk is no longer connected");
    f.enter("rest");
    CHECK(f.browser.key(press(XKB_KEY_Delete), Browser::Clock::now()));
    CHECK(f.card().typed() == 0);
    CHECK(f.calls.empty());
    f.key(press(XKB_KEY_Escape));
    CHECK_FALSE(f.card().is_open());

    // Unlocked by another program.
    f.browser.set_places({Fixture::locked()});
    f.browser.open_place(Fixture::locked());
    f.key(press(XKB_KEY_a, "a"));
    f.browser.set_places({f.unlocked()});
    CHECK(f.card().is_open());
    CHECK(f.card().typed() == 0);
    CHECK(f.card().problem() == "This disk is already unlocked");
    f.key(press(XKB_KEY_Escape));

    // Unlocking removes the locked volume, so the card stays.
    f.browser.set_places({Fixture::locked()});
    f.browser.open_place(Fixture::locked());
    f.enter("right");
    f.browser.set_places({});
    CHECK(f.card().is_open());
    f.answer({}, "connection lost");
    CHECK(f.card().is_open());
    CHECK(f.card().gave_up());
}

TEST_CASE("encrypted disks: a transfer's question does not take what is typed") {
    Fixture f;
    f.browser.open_place(Fixture::locked());
    int answers = 0;
    nordend::fs::Conflict conflict;
    conflict.name = "one.txt";
    conflict.destination = f.dir.path;
    f.browser.conflict_dialog().open(conflict, "b", [&answers](auto&&...) { ++answers; });
    f.enter("right");
    CHECK(answers == 0);
    CHECK(f.browser.conflict_dialog().is_open());
    CHECK(f.calls == std::vector<std::string>{"unlock sdc1 right"});
}

TEST_CASE("encrypted disks: the menu unlocks a locked one and locks an unlocked one") {
    Fixture f;
    const auto ids = [&f](const Place& place) {
        f.browser.place_menu(place, 10.0F, 10.0F);
        std::vector<std::string> found;
        for (const nordend::views::MenuItem& item : f.browser.context_menu().items()) {
            if (item.enabled && !item.id.starts_with("move_") && !item.id.starts_with("hide")) {
                found.push_back(item.id);
            }
        }
        return found;
    };
    CHECK(ids(Fixture::locked()) == std::vector<std::string>{"unlock", "eject"});
    CHECK(ids(f.unlocked()) == std::vector<std::string>{"unmount", "lock", "eject", "disk_usage"});
    f.browser.context_menu().close();

    f.browser.open(f.disk);
    f.settle();
    f.browser.lock_place(f.unlocked());
    f.settle();
    CHECK(f.calls == std::vector<std::string>{"lock sdc1"});
    CHECK(f.browser.columns().focused_folder()->path() != f.disk);  // left before
    CHECK(f.message() == "“backup” locked");
    f.lock_answer = "in use";
    f.browser.lock_place(f.unlocked());
    CHECK(f.message() == "“backup” is in use: close the files open from it");
}

namespace {

void write_property(dbus::Writer& w, std::string_view key, std::string_view type,
                    const std::function<void()>& value) {
    REQUIRE(w.open_dict_entry().has_value());
    REQUIRE(w.string(key).has_value());
    REQUIRE(w.open_variant(type).has_value());
    value();
    REQUIRE(w.close().has_value());
    REQUIRE(w.close().has_value());
}

void write_interface(dbus::Writer& w, std::string_view name,
                     const std::function<void()>& properties) {
    REQUIRE(w.open_dict_entry().has_value());
    REQUIRE(w.string(name).has_value());
    REQUIRE(w.open_array("{sv}").has_value());
    properties();
    REQUIRE(w.close().has_value());
    REQUIRE(w.close().has_value());
}

void write_object(dbus::Writer& w, std::string_view path, const std::function<void()>& interfaces) {
    REQUIRE(w.open_dict_entry().has_value());
    REQUIRE(w.object_path(path).has_value());
    REQUIRE(w.open_array("{sa{sv}}").has_value());
    interfaces();
    REQUIRE(w.close().has_value());
    REQUIRE(w.close().has_value());
}

// udisks2 with one USB drive holding one LUKS volume.
struct FakeUdisks {
    std::unique_ptr<dbus::Connection> connection;
    std::unique_ptr<nordend::platform::DbusLoop> bus;
    std::vector<std::string> calls;
    bool unlocked{false};
    bool mounted{false};
    int probes{0};  // how many Mounts find no file system yet
    std::string unlock_error;
    std::string lock_error;
    bool automounted{false};             // another program mounts first
    std::chrono::milliseconds delay{0};  // before Mount, Unmount and Lock are answered
    EventLoop& events;

    FakeUdisks(EventLoop& loop, const dbus::Address& address) : events{loop} {
        auto made = dbus::Connection::connect(address);
        REQUIRE(made.has_value());
        connection = std::move(*made);
        dbus::Writer body;
        REQUIRE(body.string("org.freedesktop.UDisks2").has_value());
        REQUIRE(body.uint32(0).has_value());
        bool owned = false;
        const auto sent = connection->call({.destination = "org.freedesktop.DBus",
                                            .path = "/org/freedesktop/DBus",
                                            .interface = "org.freedesktop.DBus",
                                            .member = "RequestName"},
                                           body, [&owned](const auto& reply) {
                                               REQUIRE(reply.has_value());
                                               owned = true;
                                           });
        REQUIRE(sent.has_value());
        REQUIRE(dbus::run_until(
            *connection, [&owned] { return owned; }, dbus::Connection::Clock::now() + 5s));
        connection->set_method_call_handler(
            [this](const dbus::ReceivedMessage& message) { on_call(message); });
        bus = std::make_unique<nordend::platform::DbusLoop>(loop, *connection, "fake-udisks");
    }

    void send(const dbus::Header& header, const dbus::Writer& body) const {
        REQUIRE(connection->send(header, body).has_value());
        bus->sync();
    }

    void answer(std::uint32_t serial, std::string_view sender, const dbus::Writer& body) const {
        dbus::Header header{};
        header.type = dbus::MessageType::method_return;
        header.reply_serial = serial;
        header.destination = sender;
        send(header, body);
    }

    void reply(const dbus::ReceivedMessage& call, const dbus::Writer& body) const {
        answer(call.header().serial, call.header().sender, body);
    }

    void refuse(const dbus::ReceivedMessage& call, std::string_view name,
                std::string_view message) const {
        dbus::Header header{};
        header.type = dbus::MessageType::error;
        header.reply_serial = call.header().serial;
        header.destination = call.header().sender;
        header.error_name = name;
        dbus::Writer body;
        REQUIRE(body.string(message).has_value());
        send(header, body);
    }

    void changed() const {
        dbus::Header header{};
        header.type = dbus::MessageType::signal;
        header.path = "/org/freedesktop/UDisks2";
        header.interface = "org.freedesktop.DBus.ObjectManager";
        header.member = "InterfacesAdded";
        dbus::Writer body;
        REQUIRE(body.object_path(kClearPath).has_value());
        REQUIRE(body.open_array("{sa{sv}}").has_value());
        REQUIRE(body.close().has_value());
        send(header, body);
    }

    void write_mount_points(dbus::Writer& w) const {
        write_property(w, "MountPoints", "aay", [&] {
            REQUIRE(w.open_array("ay").has_value());
            if (mounted) {
                constexpr std::string_view where{"/run/media/me/backup\0", 21};
                REQUIRE(w.bytes(std::as_bytes(std::span{where})).has_value());
            }
            REQUIRE(w.close().has_value());
        });
    }

    void write_objects(dbus::Writer& w) const {
        const auto text = [&w](std::string_view key, std::string_view value) {
            write_property(w, key, "s", [&] { REQUIRE(w.string(value).has_value()); });
        };
        const auto path = [&w](std::string_view key, std::string_view value) {
            write_property(w, key, "o", [&] { REQUIRE(w.object_path(value).has_value()); });
        };
        const auto flag = [&w](std::string_view key) {
            write_property(w, key, "b", [&] { REQUIRE(w.boolean(true).has_value()); });
        };
        REQUIRE(w.open_array("{oa{sa{sv}}}").has_value());
        write_object(w, kDrivePath, [&] {
            write_interface(w, "org.freedesktop.UDisks2.Drive", [&] {
                flag("CanPowerOff");
                text("ConnectionBus", "usb");
            });
        });
        write_object(w, kLuksPath, [&] {
            write_interface(w, "org.freedesktop.UDisks2.Block", [&] {
                text("IdUsage", "crypto");
                text("IdType", "crypto_LUKS");
                text("IdLabel", "vault");
                path("Drive", kDrivePath);
                path("CryptoBackingDevice", "/");
            });
            write_interface(w, "org.freedesktop.UDisks2.Encrypted", [] {});
        });
        if (unlocked && probes == 0) {
            write_object(w, kClearPath, [&] {
                write_interface(w, "org.freedesktop.UDisks2.Block", [&] {
                    text("IdUsage", "filesystem");
                    text("IdType", "ext4");
                    text("IdLabel", "backup");
                    path("Drive", "/");
                    path("CryptoBackingDevice", kLuksPath);
                    flag("HintSystem");
                });
                write_interface(w, "org.freedesktop.UDisks2.Filesystem",
                                [&] { write_mount_points(w); });
            });
        }
        REQUIRE(w.close().has_value());
    }

    void on_call(const dbus::ReceivedMessage& message) {
        const std::string_view member = message.header().member;
        dbus::Writer body;
        if (member == "GetManagedObjects") {
            write_objects(body);
            reply(message, body);
            return;
        }
        if (member == "GetAll") {
            REQUIRE(body.open_array("{sv}").has_value());
            write_mount_points(body);
            REQUIRE(body.close().has_value());
            reply(message, body);
            return;
        }
        const std::string_view path = message.header().path;
        const std::string target{path.substr(path.rfind('/') + 1)};
        if (member == "Unlock") {
            CHECK(message.header().signature == "sa{sv}");
            dbus::Reader reader = message.reader();
            const auto passphrase = reader.string();
            REQUIRE(passphrase.has_value());
            calls.push_back("Unlock " + target + " " + std::string{*passphrase});
            if (!unlock_error.empty()) {
                refuse(message, "org.freedesktop.UDisks2.Error.Failed", unlock_error);
                return;
            }
            unlocked = true;
            REQUIRE(body.object_path(kClearPath).has_value());
            reply(message, body);
            changed();
            return;
        }
        calls.push_back(std::string{member} + " " + target);
        if (member == "Mount") {
            if (probes > 0) {
                --probes;
                refuse(message, "org.freedesktop.DBus.Error.UnknownMethod", "No such interface");
                return;
            }
            mounted = true;
            if (automounted) {
                refuse(message, "org.freedesktop.UDisks2.Error.AlreadyMounted",
                       "Device /dev/dm-0 is already mounted at `/run/media/me/backup'.");
                changed();
                return;
            }
            REQUIRE(body.string("/run/media/me/backup").has_value());
        } else if (member == "Unmount") {
            if (!mounted) {
                refuse(message, "org.freedesktop.UDisks2.Error.NotMounted", "not mounted");
                return;
            }
            mounted = false;
        } else if (member == "Lock") {
            if (!lock_error.empty()) {
                refuse(message, "org.freedesktop.UDisks2.Error.Failed", lock_error);
                return;
            }
            unlocked = false;
        } else if (unlocked) {
            refuse(message, "org.freedesktop.UDisks2.Error.DeviceBusy",
                   "The drive in use: Encrypted device /dev/sdc1 is unlocked");
            return;
        }
        if (delay > 0ms) {
            events.add_timer(delay, 0ms,
                             [this, serial = message.header().serial,
                              sender = std::string{message.header().sender}, body] {
                                 answer(serial, sender, body);
                                 changed();
                             });
            return;
        }
        reply(message, body);
        changed();
    }
};

// A passphrase kept scrambled, so that the search does not find the needle itself.
class Needle {
public:
    static constexpr std::size_t kSize = 24;

    Needle() {
        for (std::size_t i = 0; i < kSize; ++i) {
            scrambled_.at(i) = static_cast<unsigned char>(('A' + (i * 7 % 26)) ^ kMask);
        }
    }

    [[nodiscard]] char at(std::size_t i) const {
        return static_cast<char>(scrambled_.at(i) ^ kMask);
    }

    // In the writable memory of this process.
    [[nodiscard]] std::size_t copies() const {
        const int memory = ::open("/proc/self/mem", O_RDONLY | O_CLOEXEC);
        REQUIRE(memory >= 0);
        std::vector<std::pair<std::uint64_t, std::uint64_t>> regions;
        std::ifstream maps{"/proc/self/maps"};
        for (std::string line; std::getline(maps, line);) {
            std::istringstream words{line};
            std::uint64_t from = 0;
            std::uint64_t to = 0;
            char dash = 0;
            std::string permissions;
            words >> std::hex >> from >> dash >> to >> permissions;
            // Larger ones are the sanitizers' shadow.
            if (permissions == "rw-p" && to - from <= (std::uint64_t{1} << 30U)) {
                regions.emplace_back(from, to);
            }
        }
        constexpr std::size_t chunk_size = std::size_t{1} << 20U;
        nordend::core::WipedVector<char> chunk(chunk_size + kSize);
        const auto own_from = reinterpret_cast<std::uint64_t>(chunk.data());  // NOLINT
        std::size_t found = 0;
        for (const auto& [from, to] : regions) {
            for (std::uint64_t at = from; at < to; at += chunk_size) {
                const ssize_t got =
                    ::pread(memory, chunk.data(), std::min<std::uint64_t>(chunk.size(), to - at),
                            static_cast<off_t>(at));
                if (got < static_cast<ssize_t>(kSize)) {
                    continue;
                }
                const std::string_view text{chunk.data(), static_cast<std::size_t>(got)};
                for (std::size_t i = text.find(this->at(0));
                     i < chunk_size && i + kSize <= text.size();
                     i = text.find(this->at(0), i + 1)) {
                    const std::uint64_t address = at + i;
                    if (matches(&chunk[i]) &&
                        (address < own_from || address >= own_from + chunk.size())) {
                        ++found;
                    }
                }
            }
        }
        ::close(memory);
        return found;
    }

private:
    static constexpr unsigned kMask = 0xA5;

    [[nodiscard]] bool matches(const char* text) const {
        for (std::size_t i = 0; i < kSize; ++i) {
            if (text[i] != at(i)) {  // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic)
                return false;
            }
        }
        return true;
    }

    std::array<unsigned char, kSize> scrambled_{};
};

}  // namespace

TEST_CASE("udisks: a LUKS volume is unlocked, mounted, locked and ejected") {
    const TempDir dir;
    const fs::path socket = dir.path / "bus";
    const PrivateBus daemon{socket};
    if (!daemon.running()) {
        MESSAGE("no dbus-daemon: skipped");
        return;
    }
    const auto address = dbus::parse_address("unix:path=" + socket.string());
    REQUIRE(address.has_value());
    EventLoop loop;
    FakeUdisks service{loop, *address};
    Udisks udisks{loop, [] {}, *address};
    const std::string luks_path{kLuksPath};
    const auto listed = [&](bool locked, bool mounted) {
        return run_until(loop, [&] {
            return udisks.volumes().size() == 1 && udisks.volumes()[0].locked == locked &&
                   udisks.volumes()[0].mount_point.has_value() == mounted;
        });
    };
    REQUIRE(listed(true, false));
    CHECK(udisks.volumes()[0].name == "vault");

    std::string cleartext_path;
    std::string error;
    const auto unlock = [&](std::string_view passphrase) {
        bool done = false;
        cleartext_path.clear();
        udisks.unlock(luks_path, passphrase, [&](const std::string& volume, const std::string& e) {
            cleartext_path = volume;
            error = e;
            done = true;
        });
        REQUIRE(run_until(loop, [&done] { return done; }));
    };
    const auto finish = [&](const std::function<void(Udisks::Done)>& start) {
        bool done = false;
        start([&](const std::string& e) {
            error = e;
            done = true;
        });
        REQUIRE(run_until(loop, [&done] { return done; }));
    };

    // Never sent: udisks2 would look in crypttab.
    unlock("");
    CHECK(error == "wrong passphrase");
    CHECK(service.calls.empty());

    for (const char* const refusal : {"Failed to activate device: Incorrect passphrase.",
                                      "Failed to activate device: Operation not permitted"}) {
        service.unlock_error = std::string{"Error unlocking /dev/sdc1: "} + refusal;
        unlock("wrong");
        CHECK(error == "wrong passphrase");
        CHECK(cleartext_path.empty());
    }
    service.unlock_error = "Error unlocking /dev/sdc1: Not enough memory";
    unlock("right");
    CHECK(error == "Not enough memory");
    service.unlock_error.clear();
    service.calls.clear();

    // Two Mounts fail while udisks2 is probing.
    service.probes = 2;
    unlock("right");
    CHECK(error.empty());
    CHECK(cleartext_path == kClearPath);
    fs::path where;
    finish([&](const Udisks::Done& done) {
        udisks.mount(cleartext_path, [&where, done](const fs::path& at, const std::string& e) {
            where = at;
            done(e);
        });
    });
    CHECK(error.empty());
    CHECK(where == "/run/media/me/backup");
    CHECK(service.calls == std::vector<std::string>{"Unlock sdc1 right", "Mount dm_2d0",
                                                    "Mount dm_2d0", "Mount dm_2d0"});
    REQUIRE(listed(false, true));
    CHECK(udisks.volumes()[0].encrypted == kLuksPath);

    service.calls.clear();
    finish([&](Udisks::Done done) { udisks.lock(luks_path, std::move(done)); });
    CHECK(error.empty());
    CHECK(service.calls == std::vector<std::string>{"Unmount dm_2d0", "Lock sdc1"});
    REQUIRE(listed(true, false));

    // The drive is not powered off when locking fails.
    unlock("right");
    REQUIRE(listed(false, false));
    const std::string cleartext_volume{kClearPath};
    service.lock_error = "Error locking /dev/dm-0: Device or resource busy";
    service.calls.clear();
    finish([&](Udisks::Done done) { udisks.eject(cleartext_volume, std::move(done)); });
    CHECK(error == "Device or resource busy");
    CHECK(service.calls == std::vector<std::string>{"Lock sdc1"});
    service.lock_error.clear();
    service.mounted = true;
    service.changed();
    REQUIRE(listed(false, true));
    service.calls.clear();
    finish([&](Udisks::Done done) { udisks.eject(cleartext_volume, std::move(done)); });
    CHECK(error.empty());
    CHECK(service.calls ==
          std::vector<std::string>{"Unmount dm_2d0", "Lock sdc1", "PowerOff stick"});
}

TEST_CASE("udisks: a volume another program mounted first is opened where it is") {
    const TempDir dir;
    const fs::path socket = dir.path / "bus";
    const PrivateBus daemon{socket};
    if (!daemon.running()) {
        MESSAGE("no dbus-daemon: skipped");
        return;
    }
    const auto address = dbus::parse_address("unix:path=" + socket.string());
    REQUIRE(address.has_value());
    EventLoop loop;
    FakeUdisks service{loop, *address};
    service.unlocked = true;
    service.automounted = true;
    Udisks udisks{loop, [] {}, *address};
    bool done = false;
    fs::path where;
    std::string error;
    udisks.mount(std::string{kClearPath}, [&](const fs::path& at, const std::string& problem) {
        where = at;
        error = problem;
        done = true;
    });
    REQUIRE(run_until(loop, [&done] { return done; }));
    CHECK(error.empty());
    CHECK(where == "/run/media/me/backup");
}

TEST_CASE("udisks: a volume unmounted behind the list's back is still locked") {
    const TempDir dir;
    const fs::path socket = dir.path / "bus";
    const PrivateBus daemon{socket};
    if (!daemon.running()) {
        MESSAGE("no dbus-daemon: skipped");
        return;
    }
    const auto address = dbus::parse_address("unix:path=" + socket.string());
    REQUIRE(address.has_value());
    EventLoop loop;
    FakeUdisks service{loop, *address};
    service.unlocked = true;
    service.mounted = true;
    Udisks udisks{loop, [] {}, *address};
    REQUIRE(run_until(loop, [&] {
        return !udisks.volumes().empty() && udisks.volumes()[0].mount_point.has_value();
    }));
    service.mounted = false;
    service.calls.clear();
    std::optional<std::string> error;
    udisks.lock(std::string{kLuksPath}, [&](const std::string& problem) { error = problem; });
    REQUIRE(run_until(loop, [&error] { return error.has_value(); }));
    CHECK(error->empty());
    CHECK(service.calls == std::vector<std::string>{"Unmount dm_2d0", "Lock sdc1"});
}

TEST_CASE("udisks: mounting, unmounting and locking may take longer than other calls") {
    const TempDir dir;
    const fs::path socket = dir.path / "bus";
    const PrivateBus daemon{socket};
    if (!daemon.running()) {
        MESSAGE("no dbus-daemon: skipped");
        return;
    }
    const auto address = dbus::parse_address("unix:path=" + socket.string());
    REQUIRE(address.has_value());
    EventLoop loop;
    FakeUdisks service{loop, *address};
    service.unlocked = true;
    Udisks udisks{loop, [] {}, *address, 1s, 1s, {.call = 1s, .slow = 30s}};
    REQUIRE(run_until(loop, [&] { return !udisks.volumes().empty(); }));
    service.delay = 1500ms;

    bool done = false;
    std::string error;
    udisks.mount(std::string{kClearPath}, [&](const fs::path&, const std::string& problem) {
        error = problem;
        done = true;
    });
    REQUIRE(run_until(loop, [&done] { return done; }));
    CHECK(error.empty());
    REQUIRE(run_until(loop, [&] { return udisks.volumes()[0].mount_point.has_value(); }));
    done = false;
    service.calls.clear();
    udisks.lock(std::string{kLuksPath}, [&](const std::string& problem) {
        error = problem;
        done = true;
    });
    REQUIRE(run_until(loop, [&done] { return done; }, 10s));
    CHECK(error.empty());
    CHECK(service.calls == std::vector<std::string>{"Unmount dm_2d0", "Lock sdc1"});
}

TEST_CASE("udisks: no copy of a passphrase is left in memory, sent or not") {
    const Needle needle;
    {
        // The search works: it finds this copy.
        Secret control;
        for (std::size_t i = 0; i < Needle::kSize; ++i) {
            const char character = needle.at(i);
            control.append({&character, 1});
        }
        CHECK(needle.copies() == 1);
    }
    CHECK(needle.copies() == 0);

    const TempDir dir;
    const fs::path socket = dir.path / "bus";
    PrivateBus daemon{socket};
    if (!daemon.running()) {
        MESSAGE("no dbus-daemon: skipped");
        return;
    }
    const auto address = dbus::parse_address("unix:path=" + socket.string());
    REQUIRE(address.has_value());
    EventLoop loop;
    // No udisks2 on this bus: only the daemon, another process, reads the message.
    Udisks udisks{loop, [] {}, *address};
    int answers = 0;
    std::string error;
    PassphraseCard card{
        {.redraw = [] {},
         .submit =
             [&](std::string_view passphrase) {
                 udisks.unlock(std::string{kLuksPath}, passphrase,
                               [&](const std::string& /*volume*/, const std::string& problem) {
                                   error = problem;
                                   ++answers;
                               });
             },
         .cancel = [] {}}};
    const auto type = [&] {
        for (std::size_t i = 0; i < Needle::kSize; ++i) {
            card.key(press(XKB_KEY_a, std::string{needle.at(i)}));
        }
    };

    card.open("backup");
    type();
    CHECK(card.typed() == Needle::kSize);
    card.key(press(XKB_KEY_Return));
    REQUIRE(run_until(loop, [&] { return answers == 1; }));
    CHECK_FALSE(error.empty());
    CHECK(needle.copies() == 0);

    card.open("backup");
    type();
    card.key(press(XKB_KEY_Escape));
    CHECK(needle.copies() == 0);

    // The bus goes away with the message on its way.
    card.open("backup");
    type();
    daemon.kill();
    card.key(press(XKB_KEY_Return));
    REQUIRE(run_until(loop, [&] { return answers == 2; }));
    CHECK(needle.copies() == 0);
}
