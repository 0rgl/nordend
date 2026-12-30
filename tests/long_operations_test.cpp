// The sleep lock held while transfers run and the notification after them: a private dbus-daemon
// with a logind and a notification server of our own, never the system's.

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <fcntl.h>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <poll.h>
#include <set>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>
#include <xkbcommon/xkbcommon-keysyms.h>

#include <doctest/doctest.h>

#include "nordend/core/event_loop.hpp"
#include "nordend/core/worker_pool.hpp"
#include "nordend/fs/directory_watcher.hpp"
#include "nordend/fs/mime.hpp"
#include "nordend/fs/transfer.hpp"
#include "nordend/fs/transfer_queue.hpp"
#include "nordend/platform/dbus/address.hpp"
#include "nordend/platform/dbus/connection.hpp"
#include "nordend/platform/dbus/object_server.hpp"
#include "nordend/platform/dbus/properties.hpp"
#include "nordend/platform/dbus/reader.hpp"
#include "nordend/platform/dbus/unique_fd.hpp"
#include "nordend/platform/dbus/writer.hpp"
#include "nordend/platform/dbus_loop.hpp"
#include "nordend/platform/notifier.hpp"
#include "nordend/platform/sleep_inhibitor.hpp"
#include "nordend/views/browser.hpp"
#include "private_bus.hpp"
#include "temp_dir.hpp"

using namespace std::chrono_literals;
namespace dbus = nordend::platform::dbus;
namespace fs = std::filesystem;
using nordend::core::EventLoop;
using nordend::fs::Conflict;
using nordend::fs::Resolution;
using nordend::fs::TransferId;
using nordend::fs::TransferKind;
using nordend::fs::TransferQueue;
using nordend::fs::TransferRequest;
using nordend::fs::TransferResult;
using nordend::platform::DbusLoop;
using nordend::platform::Notifier;
using nordend::platform::SleepInhibitor;
using nordend::test::PrivateBus;
using nordend::test::TempDir;
using nordend::views::Browser;

namespace {

bool run_until(EventLoop& loop, const std::function<bool()>& done) {
    bool ok = false;
    const auto poll = loop.add_timer(1ms, 1ms, [&] {
        if (done()) {
            ok = true;
            loop.quit(0);
        }
    });
    const auto watchdog = loop.add_timer(10s, 0ms, [&loop] { loop.quit(1); });
    loop.run();
    loop.remove(poll);
    loop.remove(watchdog);
    return ok;
}

void run_for(EventLoop& loop, std::chrono::milliseconds time) {
    loop.add_timer(time, 0ms, [&loop] { loop.quit(0); });
    loop.run();
}

// A mount table with dir's gvfs folder as the one gvfs mounts shares in.
fs::path gvfs_mounted_at(const fs::path& dir) {
    const fs::path table = dir / "mountinfo";
    struct stat info{};
    REQUIRE(stat((dir / "gvfs").c_str(), &info) == 0);
    std::ofstream{table} << std::format("42 1 {}:{} / {} rw - fuse.gvfsd-fuse gvfsd-fuse rw\n",
                                        major(info.st_dev), minor(info.st_dev),
                                        (dir / "gvfs").string());
    return table;
}

dbus::Address address_of(const fs::path& socket) {
    return {.kind = dbus::AddressKind::unix_path, .target = socket.string(), .guid = {}};
}

class FakeLogind {
public:
    enum class Mode { answer, refuse, silent };

    FakeLogind(EventLoop& loop, const dbus::Address& address, Mode mode) : mode_{mode} {
        auto created = dbus::Connection::connect(address);
        REQUIRE(created.has_value());
        connection_ = std::move(*created);
        const auto owned =
            dbus::request_name(*connection_, "org.freedesktop.login1", dbus::kRequestNameDoNotQueue,
                               dbus::Connection::Clock::now() + 5s);
        REQUIRE(owned.has_value());
        bus_ = std::make_unique<DbusLoop>(loop, *connection_, "fake-logind");
        server_ = std::make_unique<dbus::ObjectServer>(*connection_, [this] { bus_->sync(); });
        REQUIRE(
            server_
                ->add_interface(
                    "/org/freedesktop/login1",
                    {.name = "org.freedesktop.login1.Manager",
                     .methods =
                         {{.name = "Inhibit",
                           .in_args = {{"what", "s"}, {"who", "s"}, {"why", "s"}, {"mode", "s"}},
                           .out_args = {{"pipe_fd", "h"}},
                           .handler =
                               [this](const dbus::ReceivedMessage& message,
                                      dbus::MethodReply reply) {
                                   inhibit(message, std::move(reply));
                               }}}})
                .has_value());
    }

    // Sends the answer a silent logind kept back.
    void answer_late() {
        REQUIRE(kept_.has_value());
        answer(*kept_);
        kept_.reset();
    }

    [[nodiscard]] std::size_t calls() const { return calls_; }

    [[nodiscard]] const std::vector<std::string>& arguments() const { return arguments_; }

    [[nodiscard]] std::size_t locks_given() const { return locks_.size(); }

    // Locks whose other end is still open.
    [[nodiscard]] std::size_t locks_held() const {
        std::size_t held = 0;
        for (const dbus::UniqueFd& lock : locks_) {
            pollfd state{.fd = lock.get(), .events = 0, .revents = 0};
            if (poll(&state, 1, 0) == 0) {
                ++held;
            }
        }
        return held;
    }

private:
    void inhibit(const dbus::ReceivedMessage& message, dbus::MethodReply reply) {
        ++calls_;
        arguments_.clear();
        dbus::Reader reader = message.reader();
        for (int i = 0; i < 4; ++i) {
            const auto text = reader.string();
            REQUIRE(text.has_value());
            arguments_.emplace_back(*text);
        }
        switch (mode_) {
            case Mode::answer:
                answer(reply);
                break;
            case Mode::refuse:
                CHECK(reply
                          .error("org.freedesktop.DBus.Error.InteractiveAuthorizationRequired",
                                 "Interactive authentication required.")
                          .has_value());
                break;
            case Mode::silent:
                kept_ = std::move(reply);
                break;
        }
    }

    void answer(dbus::MethodReply& reply) {
        std::array<int, 2> pipe{-1, -1};
        REQUIRE(pipe2(pipe.data(), O_CLOEXEC) == 0);
        locks_.emplace_back(pipe[0]);
        const dbus::UniqueFd given{pipe[1]};
        dbus::Writer body;
        REQUIRE(body.unix_fd(given.get()).has_value());
        CHECK(reply.reply(body).has_value());
    }

    Mode mode_;
    std::unique_ptr<dbus::Connection> connection_;
    std::unique_ptr<DbusLoop> bus_;
    std::unique_ptr<dbus::ObjectServer> server_;
    std::size_t calls_{0};
    std::vector<std::string> arguments_;
    std::vector<dbus::UniqueFd> locks_;
    std::optional<dbus::MethodReply> kept_;
};

struct Notified {
    std::string app;
    std::uint32_t replaces{0};
    std::string icon;
    std::string summary;
    std::string body;
    std::vector<std::string> actions;
    std::map<std::string, std::string> hints;
    std::int32_t timeout{0};
};

class FakeNotifications {
public:
    FakeNotifications(EventLoop& loop, const dbus::Address& address) {
        auto created = dbus::Connection::connect(address);
        REQUIRE(created.has_value());
        connection_ = std::move(*created);
        const auto owned =
            dbus::request_name(*connection_, "org.freedesktop.Notifications",
                               dbus::kRequestNameDoNotQueue, dbus::Connection::Clock::now() + 5s);
        REQUIRE(owned.has_value());
        bus_ = std::make_unique<DbusLoop>(loop, *connection_, "fake-notifications");
        server_ = std::make_unique<dbus::ObjectServer>(*connection_, [this] { bus_->sync(); });
        REQUIRE(server_
                    ->add_interface("/org/freedesktop/Notifications",
                                    {.name = "org.freedesktop.Notifications",
                                     .methods = {{.name = "Notify",
                                                  .in_args = {{"app_name", "s"},
                                                              {"replaces_id", "u"},
                                                              {"app_icon", "s"},
                                                              {"summary", "s"},
                                                              {"body", "s"},
                                                              {"actions", "as"},
                                                              {"hints", "a{sv}"},
                                                              {"expire_timeout", "i"}},
                                                  .out_args = {{"id", "u"}},
                                                  .handler =
                                                      [this](const dbus::ReceivedMessage& message,
                                                             dbus::MethodReply reply) {
                                                          notify(message, std::move(reply));
                                                      }}}})
                    .has_value());
    }

    [[nodiscard]] const std::vector<Notified>& shown() const { return shown_; }

    void emit_activation_token(std::uint32_t id, std::string_view token) {
        dbus::Writer body;
        REQUIRE(body.uint32(id).has_value());
        REQUIRE(body.string(token).has_value());
        emit_signal("ActivationToken", body);
    }

    void emit_action_invoked(std::uint32_t id, std::string_view action) {
        dbus::Writer body;
        REQUIRE(body.uint32(id).has_value());
        REQUIRE(body.string(action).has_value());
        emit_signal("ActionInvoked", body);
    }

    void emit_closed(std::uint32_t id, std::uint32_t reason = 2) {
        dbus::Writer body;
        REQUIRE(body.uint32(id).has_value());
        REQUIRE(body.uint32(reason).has_value());
        emit_signal("NotificationClosed", body);
    }

private:
    void emit_signal(std::string_view member, const dbus::Writer& body) {
        dbus::Header header{};
        header.type = dbus::MessageType::signal;
        header.path = "/org/freedesktop/Notifications";
        header.interface = "org.freedesktop.Notifications";
        header.member = member;
        REQUIRE(connection_->send(header, body).has_value());
        bus_->sync();
    }

    void notify(const dbus::ReceivedMessage& message, dbus::MethodReply reply) {
        dbus::Reader reader = message.reader();
        Notified got;
        got.app = std::string{reader.string().value()};
        got.replaces = reader.uint32().value();
        got.icon = std::string{reader.string().value()};
        got.summary = std::string{reader.string().value()};
        got.body = std::string{reader.string().value()};
        REQUIRE(reader.enter_array().has_value());
        while (!reader.at_end()) {
            got.actions.emplace_back(reader.string().value());
        }
        REQUIRE(reader.leave().has_value());
        REQUIRE(dbus::read_properties(
                    reader,
                    [&](std::string_view key,
                        dbus::VariantReader& value) -> std::expected<void, dbus::Error> {
                        CHECK(value.read_string(got.hints[std::string{key}]).value());
                        return {};
                    })
                    .has_value());
        got.timeout = reader.int32().value();
        shown_.push_back(std::move(got));
        dbus::Writer body;
        REQUIRE(body.uint32(static_cast<std::uint32_t>(shown_.size())).has_value());
        CHECK(reply.reply(body).has_value());
    }

    std::unique_ptr<dbus::Connection> connection_;
    std::unique_ptr<DbusLoop> bus_;
    std::unique_ptr<dbus::ObjectServer> server_;
    std::vector<Notified> shown_;
};

std::size_t open_descriptors() {
    std::size_t count = 0;
    for ([[maybe_unused]] const auto& entry : fs::directory_iterator{"/proc/self/fd"}) {
        ++count;
    }
    return count;
}

}  // namespace

TEST_CASE("transfer queue: working is false while paused, asking, cancelled and done") {
    const TempDir dir;
    const fs::path from = dir.path / "from";
    const fs::path to = dir.path / "to";
    fs::create_directories(from);
    fs::create_directories(to);
    for (const char* name : {"a.txt", "b.txt", "c.txt"}) {
        std::ofstream{from / name} << "new";
        std::ofstream{to / name} << "old";
    }
    EventLoop loop;
    std::vector<bool> states;
    std::vector<TransferResult> results;
    std::function<void(Resolution)> answer;
    bool answer_at_once = false;
    std::optional<TransferQueue> queue;
    queue.emplace(
        loop, nullptr,
        [&](const Conflict& /*conflict*/, std::function<void(Resolution)> reply) {
            if (answer_at_once) {
                reply(Resolution::skip);
            } else {
                answer = std::move(reply);
            }
        },
        [&](TransferId /*id*/, const TransferRequest& /*request*/, const TransferResult& result) {
            results.push_back(result);
        });
    queue->set_working_handler([&](bool working) { states.push_back(working); });
    const auto copy = [&](std::vector<std::string> names) {
        return queue->submit({.kind = TransferKind::copy,
                              .source = from,
                              .names = std::move(names),
                              .destination = to});
    };
    using States = std::vector<bool>;
    // A transfer may be over before the loop hears that it started.
    const auto once_or_never = [&] { return states.empty() || states == States{true, false}; };

    SUBCASE("answers that need no question do not interrupt it, nor does the next transfer") {
        answer_at_once = true;
        copy({"a.txt", "b.txt", "c.txt"});
        copy({"a.txt", "b.txt"});
        REQUIRE(run_until(loop, [&] { return results.size() == 2; }));
        run_for(loop, 20ms);
        CHECK(once_or_never());
    }

    SUBCASE("a question and a pause") {
        copy({"a.txt", "b.txt"});
        REQUIRE(run_until(loop, [&] { return states.size() == 2; }));
        CHECK(answer);
        CHECK(states == States{true, false});

        queue->pause();
        answer(Resolution::skip);
        run_for(loop, 30ms);
        CHECK(results.empty());
        CHECK_FALSE(states.back());

        answer_at_once = true;
        states.clear();
        queue->resume();
        CHECK(states == States{true});
        REQUIRE(run_until(loop, [&] { return states.size() == 2; }));
        CHECK(results.size() == 1);
        CHECK(states == States{true, false});
    }

    SUBCASE("paused between two transfers") {
        copy({"a.txt"});
        const TransferId second = copy({"b.txt"});
        REQUIRE(run_until(loop, [&] { return states.size() == 2; }));
        queue->pause();
        answer(Resolution::skip);
        REQUIRE(run_until(loop, [&] { return results.size() == 1; }));
        run_for(loop, 30ms);
        CHECK_FALSE(states.back());
        CHECK(queue->cancel(second));
        REQUIRE(run_until(loop, [&] { return results.size() == 2; }));
        CHECK_FALSE(states.back());
    }

    SUBCASE("cancelled while asking") {
        const TransferId id = copy({"a.txt", "b.txt"});
        REQUIRE(run_until(loop, [&] { return states.size() == 2; }));
        CHECK(queue->cancel(id));
        REQUIRE(run_until(loop, [&] { return results.size() == 1; }));
        run_for(loop, 20ms);
        CHECK(results.front().cancelled);
        CHECK(states == States{true, false});
    }

    SUBCASE("cancelled while working: at once, not when the transfer notices") {
        answer_at_once = true;
        queue->set_working_handler([&](bool working) {
            states.push_back(working);
            if (working) {
                queue->cancel_all();
                CHECK(states == States{true, false});
            }
        });
        copy({"a.txt", "b.txt"});
        REQUIRE(run_until(loop, [&] { return queue->pending() == 0; }));
        run_for(loop, 20ms);
        CHECK(states == States{true, false});
    }

    SUBCASE("a transfer that fails") {
        copy({"missing.txt"});
        REQUIRE(run_until(loop, [&] { return results.size() == 1; }));
        run_for(loop, 20ms);
        CHECK(once_or_never());
    }

    SUBCASE("destroyed while asking: nothing is called afterwards") {
        copy({"a.txt"});
        REQUIRE(run_until(loop, [&] { return states.size() == 2; }));
        queue.reset();
        run_for(loop, 20ms);
        CHECK(states == States{true, false});
    }
}

TEST_CASE("transfer queue: working until the last thread copying stops") {
    const TempDir dir;
    const fs::path from = dir.path / "from";
    const fs::path to = dir.path / "gvfs" / "dav:host=cloud.example";
    fs::create_directories(from);
    fs::create_directories(to);
    for (const char* name : {"a.txt", "b.txt", "c.txt"}) {
        std::ofstream{from / name} << name;
    }
    std::ofstream{to / "c.txt"} << "taken";

    // Uploads that last until let go.
    std::mutex mutex;
    std::condition_variable changed;
    std::set<std::string> uploading;
    std::set<std::string> let_go;
    const auto release = [&](const std::string& content) {
        {
            const std::scoped_lock lock{mutex};
            let_go.insert(content);
        }
        changed.notify_all();
    };
    const auto uploads = [&] {
        const std::scoped_lock lock{mutex};
        return uploading.size();
    };

    EventLoop loop;
    std::vector<bool> states;
    std::vector<TransferResult> results;
    std::function<void(Resolution)> answer;
    TransferQueue queue{loop, nullptr,
                        [&](const Conflict& /*conflict*/, std::function<void(Resolution)> reply) {
                            answer = std::move(reply);
                        },
                        [&](TransferId /*id*/, const TransferRequest& /*request*/,
                            const TransferResult& result) { results.push_back(result); }};
    queue.set_working_handler([&](bool working) { states.push_back(working); });
    queue.set_upload_handler([&](const nordend::fs::UploadRequest& request,
                                 const nordend::core::CancelToken& token,
                                 const std::function<void(std::uint64_t)>& /*progress*/) {
        std::string content(request.size, ' ');
        CHECK(pread(request.source_fd, content.data(), content.size(), 0) ==
              static_cast<ssize_t>(content.size()));
        std::unique_lock lock{mutex};
        uploading.insert(content);
        while (!let_go.contains(content) && !token.cancelled()) {
            changed.wait_for(lock, 1ms);
        }
        uploading.erase(content);
        if (token.cancelled()) {
            return nordend::fs::UploadResult{.status = nordend::fs::UploadStatus::cancelled};
        }
        std::ofstream{request.part_path} << content;
        return nordend::fs::UploadResult{.status = nordend::fs::UploadStatus::done};
    });
    const auto copy = [&](std::vector<std::string> names) {
        return queue.submit({.kind = TransferKind::copy,
                             .source = from,
                             .names = std::move(names),
                             .destination = to,
                             .mount_table = gvfs_mounted_at(dir.path)});
    };
    using States = std::vector<bool>;

    SUBCASE("a question while other files are still copied") {
        copy({"a.txt", "b.txt", "c.txt"});
        REQUIRE(run_until(loop, [&] { return answer && uploads() == 2; }));
        run_for(loop, 30ms);
        CHECK(states == States{true});
        release("a.txt");
        run_for(loop, 30ms);
        CHECK(states == States{true});
        release("b.txt");
        CHECK(run_until(loop, [&] { return states.size() == 2; }));
        CHECK(states == States{true, false});
        if (answer) {
            answer(Resolution::skip);
        }
        REQUIRE(run_until(loop, [&] { return results.size() == 1 && !states.back(); }));
        CHECK(states == States{true, false, true, false});
    }

    SUBCASE("a pause while a file is still sent") {
        std::vector<std::string> names;  // more than the threads that copy
        for (int i = 0; i < 12; ++i) {
            names.push_back(std::format("{:02}.txt", i));
            std::ofstream{from / names.back()} << names.back();
        }
        copy(names);
        REQUIRE(run_until(loop, [&] { return uploads() == 8; }));
        run_for(loop, 10ms);
        queue.pause();
        const std::set<std::string> sent = [&] {
            const std::scoped_lock lock{mutex};
            return uploading;
        }();
        for (const std::string& name : sent) {
            if (name != *sent.begin()) {
                release(name);
            }
        }
        REQUIRE(run_until(loop, [&] { return uploads() == 1; }));
        run_for(loop, 30ms);
        CHECK(states == States{true});
        release(*sent.begin());
        CHECK(run_until(loop, [&] { return states.size() == 2; }));
        run_for(loop, 30ms);
        CHECK(states == States{true, false});
        CHECK(results.empty());
        for (const std::string& name : names) {
            release(name);
        }
        queue.resume();
        REQUIRE(run_until(loop, [&] { return results.size() == 1 && !states.back(); }));
        CHECK(states == States{true, false, true, false});
        CHECK(results.front().errors.empty());
    }

    SUBCASE("cancelled before the loop heard that it started") {
        const TransferId id = copy({"a.txt"});
        while (uploads() == 0) {
            std::this_thread::sleep_for(1ms);
        }
        CHECK(queue.cancel(id));
        REQUIRE(run_until(loop, [&] { return results.size() == 1; }));
        run_for(loop, 20ms);
        CHECK(results.front().cancelled);
        CHECK(states.empty());
    }
}

TEST_CASE("sleep lock: held only while work goes on") {
    const std::size_t descriptors = open_descriptors();
    {
        const TempDir dir;
        const fs::path socket = dir.path / "bus";
        const PrivateBus daemon{socket};
        if (!daemon.running()) {
            MESSAGE("no dbus-daemon: skipped");
            return;
        }
        const dbus::Address address = address_of(socket);
        EventLoop loop;
        std::optional<SleepInhibitor> inhibitor;

        SUBCASE("taken, kept without a connection, and released") {
            FakeLogind logind{loop, address, FakeLogind::Mode::answer};
            inhibitor.emplace(loop, address, 1ms, 5s);
            inhibitor->set_active(true);
            inhibitor->set_active(true);
            REQUIRE(run_until(loop, [&] { return inhibitor->held() && !inhibitor->connected(); }));
            CHECK(logind.arguments() ==
                  std::vector<std::string>{"sleep", "Nordend", "Working on files", "block"});
            CHECK(logind.locks_held() == 1);

            inhibitor->set_active(false);
            CHECK_FALSE(inhibitor->held());
            CHECK(run_until(loop, [&] { return logind.locks_held() == 0; }));

            inhibitor->set_active(true);
            REQUIRE(run_until(loop, [&] { return inhibitor->held(); }));
            CHECK(logind.calls() == 2);
            CHECK(logind.locks_held() == 1);

            // The window closes while a transfer still runs.
            inhibitor.reset();
            CHECK(run_until(loop, [&] { return logind.locks_held() == 0; }));
        }

        SUBCASE("work shorter than the delay never reaches the bus") {
            const FakeLogind logind{loop, address, FakeLogind::Mode::answer};
            inhibitor.emplace(loop, address, 50ms, 5s);
            for (int i = 0; i < 5; ++i) {
                inhibitor->set_active(true);
                run_for(loop, 5ms);
                CHECK_FALSE(inhibitor->connected());
                inhibitor->set_active(false);
            }
            run_for(loop, 80ms);
            CHECK(logind.calls() == 0);
        }

        SUBCASE("refused") {
            const FakeLogind logind{loop, address, FakeLogind::Mode::refuse};
            inhibitor.emplace(loop, address, 1ms, 5s);
            inhibitor->set_active(true);
            REQUIRE(
                run_until(loop, [&] { return logind.calls() == 1 && !inhibitor->connected(); }));
            CHECK_FALSE(inhibitor->held());
        }

        SUBCASE("no answer: given up after the timeout, and not asked again") {
            const FakeLogind logind{loop, address, FakeLogind::Mode::silent};
            inhibitor.emplace(loop, address, 1ms, 50ms);
            inhibitor->set_active(true);
            REQUIRE(run_until(loop, [&] { return logind.calls() == 1; }));
            CHECK(run_until(loop, [&] { return !inhibitor->connected(); }));
            run_for(loop, 80ms);
            CHECK_FALSE(inhibitor->held());
            CHECK(logind.calls() == 1);
        }

        SUBCASE("an answer after the work is done holds nothing") {
            FakeLogind logind{loop, address, FakeLogind::Mode::silent};
            inhibitor.emplace(loop, address, 1ms, 5s);
            inhibitor->set_active(true);
            REQUIRE(run_until(loop, [&] { return logind.calls() == 1; }));
            inhibitor->set_active(false);
            logind.answer_late();
            CHECK(run_until(loop, [&] { return logind.locks_held() == 0; }));
            CHECK(logind.locks_given() == 1);
            CHECK_FALSE(inhibitor->held());
        }

        SUBCASE("no logind on the bus") {
            inhibitor.emplace(loop, address, 1ms, 5s);
            inhibitor->set_active(true);
            run_for(loop, 10ms);
            CHECK(run_until(loop, [&] { return !inhibitor->connected(); }));
            CHECK_FALSE(inhibitor->held());
        }

        SUBCASE("no bus") {
            inhibitor.emplace(loop, address_of(dir.path / "missing"), 1ms, 5s);
            inhibitor->set_active(true);
            run_for(loop, 10ms);
            CHECK_FALSE(inhibitor->connected());
            CHECK_FALSE(inhibitor->held());
            inhibitor->set_active(false);
        }

        SUBCASE("closed while asking") {
            const FakeLogind logind{loop, address, FakeLogind::Mode::silent};
            inhibitor.emplace(loop, address, 1ms, 5s);
            inhibitor->set_active(true);
            REQUIRE(run_until(loop, [&] { return logind.calls() == 1; }));
            inhibitor.reset();
            run_for(loop, 5ms);
        }
    }
    CHECK(open_descriptors() == descriptors);
}

TEST_CASE("notifications: shown over one connection, kept until closed") {
    const std::size_t descriptors = open_descriptors();
    {
        const TempDir dir;
        const fs::path socket = dir.path / "bus";
        const PrivateBus daemon{socket};
        if (!daemon.running()) {
            MESSAGE("no dbus-daemon: skipped");
            return;
        }
        const dbus::Address address = address_of(socket);
        EventLoop loop;

        SUBCASE("shown") {
            const FakeNotifications server{loop, address};
            Notifier notifier{loop, address};
            CHECK_FALSE(notifier.connected());
            notifier.show({.summary = "Done", .body = {}});
            notifier.show({.summary = "Failed", .body = "Why", .error = true});
            REQUIRE(run_until(loop, [&] { return server.shown().size() == 2; }));
            const Notified& first = server.shown().front();
            CHECK(first.app == "Nordend");
            CHECK(first.replaces == 0);
            CHECK(first.icon == "nordend");
            CHECK(first.summary == "Done");
            CHECK(first.body.empty());
            CHECK(first.actions.empty());
            CHECK(first.timeout == -1);
            CHECK(first.hints ==
                  std::map<std::string, std::string>{{"category", "transfer.complete"},
                                                     {"desktop-entry", "nordend"}});
            CHECK(server.shown().back().body == "Why");
            CHECK(server.shown().back().hints.at("category") == "transfer.error");

            run_for(loop, 10ms);
            CHECK(notifier.connected());
            notifier.close();
            CHECK_FALSE(notifier.connected());
            notifier.show({.summary = "Again", .body = {}});
            CHECK(run_until(loop, [&] { return server.shown().size() == 3; }));
        }

        SUBCASE("what is on its way when the program ends is sent first") {
            EventLoop server_loop;
            const FakeNotifications server{server_loop, address};
            std::thread serving{[&] { server_loop.run(); }};
            Notifier notifier{loop, address};
            notifier.show({.summary = "Done", .body = {}});
            notifier.finish(5s);
            server_loop.post([&] { server_loop.quit(0); });
            serving.join();
            CHECK(server.shown().size() == 1);
            CHECK(server.shown().front().actions.empty());
            CHECK_FALSE(notifier.connected());
        }

        SUBCASE("action in Notify, click with and without token") {
            FakeNotifications server{loop, address};
            Notifier notifier{loop, address};
            std::vector<std::string> clicked;
            notifier.show({.summary = "Done", .body = {}},
                          [&](const std::string& token) { clicked.push_back(token); });
            REQUIRE(run_until(loop, [&] { return server.shown().size() == 1; }));
            CHECK(server.shown().front().actions == std::vector<std::string>{"default", "Show"});

            server.emit_action_invoked(1, "default");
            REQUIRE(run_until(loop, [&] { return clicked.size() == 1; }));
            CHECK(clicked.back().empty());

            server.emit_activation_token(1, "tok-42");
            server.emit_action_invoked(1, "default");
            REQUIRE(run_until(loop, [&] { return clicked.size() == 2; }));
            CHECK(clicked.back() == "tok-42");

            server.emit_activation_token(1, std::string(2048, 'x'));
            server.emit_action_invoked(1, "default");
            REQUIRE(run_until(loop, [&] { return clicked.size() == 3; }));
            CHECK(clicked.back().empty());
        }

        SUBCASE("foreign id, other key, foreign sender and closed notification do nothing") {
            FakeNotifications server{loop, address};
            Notifier notifier{loop, address};
            std::vector<std::string> clicked;
            notifier.show({.summary = "Done", .body = {}},
                          [&](const std::string& token) { clicked.push_back(token); });
            REQUIRE(run_until(loop, [&] { return server.shown().size() == 1; }));
            run_for(loop, 10ms);

            server.emit_activation_token(99, "wrong-id");
            server.emit_action_invoked(99, "default");
            server.emit_action_invoked(1, "open");

            auto stranger_conn = dbus::Connection::connect(address);
            REQUIRE(stranger_conn.has_value());
            DbusLoop stranger_bus{loop, **stranger_conn, "stranger"};
            REQUIRE(run_until(loop, [&] { return (*stranger_conn)->ready(); }));
            {
                dbus::Writer body;
                REQUIRE(body.uint32(1).has_value());
                REQUIRE(body.string("default").has_value());
                dbus::Header header{};
                header.type = dbus::MessageType::signal;
                header.path = "/org/freedesktop/Notifications";
                header.interface = "org.freedesktop.Notifications";
                header.member = "ActionInvoked";
                REQUIRE((*stranger_conn)->send(header, body).has_value());
                stranger_bus.sync();
            }
            run_for(loop, 30ms);
            CHECK(clicked.empty());

            server.emit_closed(1);
            run_for(loop, 10ms);
            server.emit_action_invoked(1, "default");
            run_for(loop, 30ms);
            CHECK(clicked.empty());

            notifier.show({.summary = "Second", .body = {}},
                          [&](const std::string& token) { clicked.push_back(token); });
            REQUIRE(run_until(loop, [&] { return server.shown().size() == 2; }));
            run_for(loop, 10ms);
            notifier.close();
            server.emit_action_invoked(2, "default");
            run_for(loop, 30ms);
            CHECK(clicked.empty());
        }

        SUBCASE("restarted server cannot trigger an old notification id") {
            std::optional<FakeNotifications> server;
            server.emplace(loop, address);
            Notifier notifier{loop, address};
            std::vector<std::string> clicked;
            notifier.show({.summary = "Old", .body = {}},
                          [&](const std::string& token) { clicked.push_back(token); });
            REQUIRE(run_until(loop, [&] { return server->shown().size() == 1; }));
            run_for(loop, 10ms);

            server.reset();
            server.emplace(loop, address);
            server->emit_action_invoked(1, "default");
            run_for(loop, 30ms);
            CHECK(clicked.empty());

            notifier.show({.summary = "New", .body = {}},
                          [&](const std::string& token) { clicked.push_back(token); });
            REQUIRE(run_until(loop, [&] { return server->shown().size() == 1; }));
            server->emit_action_invoked(1, "default");
            REQUIRE(run_until(loop, [&] { return clicked.size() == 1; }));
        }

        SUBCASE("close_after keeps the connection open for an in-flight click") {
            FakeNotifications server{loop, address};
            Notifier notifier{loop, address};
            std::vector<std::string> clicked;
            notifier.show({.summary = "Done", .body = {}},
                          [&](const std::string& token) { clicked.push_back(token); });
            REQUIRE(run_until(loop, [&] { return server.shown().size() == 1; }));
            run_for(loop, 10ms);

            notifier.close_after(80ms);
            server.emit_activation_token(1, "late-tok");
            server.emit_action_invoked(1, "default");
            REQUIRE(run_until(loop, [&] { return clicked.size() == 1; }));
            CHECK(clicked.front() == "late-tok");
            CHECK(run_until(loop, [&] { return !notifier.connected(); }));
        }

        SUBCASE("a server that does not answer holds the end up only for the time given") {
            Notifier notifier{loop, address};
            const auto start = std::chrono::steady_clock::now();
            notifier.finish(5s);  // nothing on its way
            CHECK(std::chrono::steady_clock::now() - start < 1s);
            const FakeNotifications server{loop, address};  // its loop does not run
            notifier.show({.summary = "Done", .body = {}});
            notifier.finish(50ms);
            CHECK(std::chrono::steady_clock::now() - start < 2s);
            CHECK_FALSE(notifier.connected());
        }

        SUBCASE("no server, and no bus") {
            Notifier notifier{loop, address};
            notifier.show({.summary = "Done", .body = {}});
            run_for(loop, 20ms);
            Notifier nowhere{loop, address_of(dir.path / "missing")};
            nowhere.show({.summary = "Done", .body = {}});
            CHECK_FALSE(nowhere.connected());
        }
    }
    CHECK(open_descriptors() == descriptors);
}

TEST_CASE("browser: operations are reported when the last one is done, unless cancelled") {
    const TempDir dir;
    const fs::path from = dir.path / "from";
    const fs::path to = dir.path / "to";
    fs::create_directories(from);
    fs::create_directories(to);
    std::ofstream{from / "a.txt"} << "new";
    std::ofstream{from / "b.txt"} << "new";
    std::ofstream{to / "a.txt"} << "old";

    EventLoop loop;
    nordend::core::WorkerPool pool{loop, 2};
    nordend::fs::DirectoryWatcher watcher{loop};
    Browser browser{
        loop,    pool,
        watcher, nordend::fs::MimeDatabase::load(),
        [] {},   [](nordend::ui::CursorShape) {},
    };
    browser.set_home_trash(dir.path / "Trash");
    std::vector<Browser::OperationsDone> reported;
    browser.set_operations_done_handler(
        [&](const Browser::OperationsDone& done) { reported.push_back(done); });
    const auto show = [&](const fs::path& folder) {
        browser.open(folder);
        browser.set_mode(Browser::Mode::details);
        REQUIRE(run_until(loop, [&] {
            return browser.details().folder() && browser.details().folder()->path() == folder &&
                   !browser.details().folder()->model().loading();
        }));
    };
    const auto copy = [&](const char* name) {
        show(from);
        browser.details().folder()->select_name(name);
        browser.take_selection(false);
        show(to);
        browser.paste();
    };
    const auto idle = [&] { return browser.transfers_pending() == 0; };

    SUBCASE("two operations, one report") {
        copy("a.txt");  // waits for an answer
        REQUIRE(run_until(loop, [&] { return browser.conflict_dialog().is_open(); }));
        run_for(loop, 30ms);
        copy("b.txt");
        CHECK(reported.empty());
        nordend::ui::KeyEvent enter;
        enter.keysym = XKB_KEY_Return;
        CHECK(browser.key(enter, Browser::Clock::now()));
        REQUIRE(run_until(loop, idle));
        REQUIRE(reported.size() == 1);
        CHECK(reported.front().count == 2);
        CHECK_FALSE(reported.front().problems);
        CHECK(reported.front().time >= 30ms);
        REQUIRE(reported.front().result.has_value());
        CHECK(reported.front().result->folder == to);
        CHECK(reported.front().result->names == std::vector<std::string>{"a 2.txt", "b.txt"});
    }

    SUBCASE("copy, compress, extract and trash report the right destination") {
        copy("b.txt");
        REQUIRE(run_until(loop, idle));
        REQUIRE(reported.size() == 1);
        REQUIRE(reported.back().result.has_value());
        CHECK(reported.back().result->folder == to);
        CHECK(reported.back().result->names == std::vector<std::string>{"b.txt"});
        CHECK_FALSE(reported.back().quitting);

        show(from);
        browser.details().folder()->select_name("b.txt");
        browser.compress(false);
        REQUIRE(run_until(loop, [&] { return reported.size() == 2 && idle(); }));
        REQUIRE(reported.back().result.has_value());
        CHECK(reported.back().result->folder == from);
        CHECK(reported.back().result->names == std::vector<std::string>{"b.zip"});
        nordend::ui::KeyEvent escape;
        escape.keysym = XKB_KEY_Escape;
        browser.key(escape, Browser::Clock::now());

        const fs::path unpack = dir.path / "unpack";
        fs::create_directories(unpack);
        fs::rename(from / "b.zip", unpack / "b.zip");
        browser.extract_here(unpack / "b.zip");
        REQUIRE(run_until(loop, [&] { return reported.size() == 3 && idle(); }));
        REQUIRE(reported.back().result.has_value());
        CHECK(reported.back().result->folder == unpack);
        CHECK(reported.back().result->names == std::vector<std::string>{"b.txt"});

        show(to);
        browser.details().folder()->select_name("b.txt");
        nordend::ui::KeyEvent del;
        del.keysym = XKB_KEY_Delete;
        CHECK(browser.key(del, Browser::Clock::now()));
        REQUIRE(run_until(loop, [&] { return reported.size() == 4 && idle(); }));
        CHECK_FALSE(reported.back().result.has_value());
    }

    SUBCASE("show_operation_result reuses open tab, respects selection and keeps dialogs open") {
        copy("b.txt");
        REQUIRE(run_until(loop, idle));
        REQUIRE(reported.size() == 1);
        REQUIRE(reported.back().result.has_value());
        const Browser::OperationsDone::Result copied = *reported.back().result;

        browser.open_tab(from, true);
        REQUIRE(run_until(loop, [&] {
            return browser.details().folder() && browser.details().folder()->path() == from &&
                   !browser.details().folder()->model().loading();
        }));
        browser.close_tab(0);
        REQUIRE(browser.tab_count() == 1);

        browser.show_operation_result(copied);
        REQUIRE(run_until(loop, [&] {
            return browser.details().folder() && browser.details().folder()->path() == to &&
                   !browser.details().folder()->model().loading();
        }));
        CHECK(browser.tab_count() == 2);
        CHECK(browser.details().folder()->selected_names() == std::vector<std::string>{"b.txt"});

        browser.select_tab(0);
        browser.show_operation_result(copied);
        REQUIRE(run_until(loop, [&] {
            return browser.details().folder() && browser.details().folder()->path() == to;
        }));
        CHECK(browser.tab_count() == 2);
        CHECK(browser.details().folder()->selected_names() == std::vector<std::string>{"b.txt"});

        browser.details().folder()->select_name("a.txt");
        browser.select_tab(0);
        browser.show_operation_result(copied);
        REQUIRE(run_until(loop, [&] {
            return browser.details().folder() && browser.details().folder()->path() == to;
        }));
        CHECK(browser.details().folder()->selected_names() == std::vector<std::string>{"a.txt"});

        nordend::ui::KeyEvent shift_del;
        shift_del.keysym = XKB_KEY_Delete;
        shift_del.modifiers.shift = true;
        CHECK(browser.key(shift_del, Browser::Clock::now()));
        REQUIRE(browser.confirm_dialog().is_open());
        browser.select_tab(0);
        browser.show_operation_result(copied);
        REQUIRE(run_until(loop, [&] {
            return browser.details().folder() && browser.details().folder()->path() == to;
        }));
        CHECK(browser.confirm_dialog().is_open());
        CHECK(fs::exists(to / "a.txt"));

        browser.show_operation_result(
            {.folder = dir.path / "gone", .names = {"x.txt"}, .started = {}});
        REQUIRE(run_until(loop, [&] { return browser.status_bar().message().contains("gone"); }));
        CHECK(browser.tab_count() == 2);
    }

    SUBCASE("refused operation does not replace an earlier result") {
        const fs::path sub = from / "sub";
        const fs::path inside = sub / "inside";
        fs::create_directories(inside);

        copy("a.txt");  // waits for conflict answer
        REQUIRE(run_until(loop, [&] { return browser.conflict_dialog().is_open(); }));
        show(from);
        browser.details().folder()->select_name("sub");
        browser.take_selection(false);
        show(inside);
        browser.paste();  // refused: copying sub into itself

        nordend::ui::KeyEvent enter;
        enter.keysym = XKB_KEY_Return;
        CHECK(browser.key(enter, Browser::Clock::now()));
        REQUIRE(run_until(loop, idle));
        REQUIRE(reported.size() == 1);
        CHECK(reported.front().count == 2);
        CHECK(reported.front().problems);
        REQUIRE(reported.front().result.has_value());
        CHECK(reported.front().result->folder == to);
        CHECK(reported.front().result->names == std::vector<std::string>{"a 2.txt"});
    }

    SUBCASE("renamed item before click leaves selection alone and ignores a later file") {
        copy("b.txt");
        REQUIRE(run_until(loop, idle));
        REQUIRE(reported.size() == 1);
        REQUIRE(reported.back().result.has_value());

        fs::rename(to / "b.txt", to / "renamed.txt");
        REQUIRE(run_until(loop, [&] {
            const auto& entries = browser.details().folder()->entries();
            return std::ranges::any_of(entries,
                                       [](const auto& e) { return e.name == "renamed.txt"; }) &&
                   std::ranges::none_of(entries, [](const auto& e) { return e.name == "b.txt"; });
        }));
        browser.details().folder()->select_name("a.txt");
        const Browser::OperationsDone::Result stale{
            .folder = to,
            .names = {"b.txt"},
            .started = nordend::views::Folder::PickClock::now(),
        };

        browser.open_tab(from, true);
        REQUIRE(run_until(loop, [&] {
            return browser.details().folder() && browser.details().folder()->path() == from &&
                   !browser.details().folder()->model().loading();
        }));
        browser.show_operation_result(stale);
        REQUIRE(run_until(loop, [&] {
            return browser.details().folder() && browser.details().folder()->path() == to;
        }));
        CHECK(browser.details().folder()->selected_names() == std::vector<std::string>{"a.txt"});

        std::ofstream{to / "b.txt"} << "later";
        REQUIRE(run_until(loop, [&] {
            const auto& entries = browser.details().folder()->entries();
            return std::ranges::any_of(entries, [](const auto& e) { return e.name == "b.txt"; });
        }));
        CHECK_FALSE(browser.details().folder()->is_selected("b.txt"));
        CHECK(browser.details().folder()->selected_names() == std::vector<std::string>{"a.txt"});

        // Same for a freshly opened tab whose listing loads after the click.
        browser.select_tab(1);
        browser.close_tab(0);
        fs::remove(to / "b.txt");
        browser.show_operation_result(stale);
        REQUIRE(run_until(loop, [&] {
            return browser.details().folder() && browser.details().folder()->path() == to &&
                   !browser.details().folder()->model().loading();
        }));
        CHECK(browser.details().folder()->selected_names().empty());
        CHECK_FALSE(browser.details().folder()->is_selected("b.txt"));

        std::ofstream{to / "b.txt"} << "later2";
        REQUIRE(run_until(loop, [&] {
            const auto& entries = browser.details().folder()->entries();
            return std::ranges::any_of(entries, [](const auto& e) { return e.name == "b.txt"; });
        }));
        CHECK_FALSE(browser.details().folder()->is_selected("b.txt"));
        CHECK(browser.details().folder()->selected_names().empty());
    }

    SUBCASE("stale probe is dropped when the user navigates, and the latest click wins") {
        const fs::path other = dir.path / "other";
        fs::create_directories(other);
        std::ofstream{other / "c.txt"} << "other";
        show(from);

        struct Gate {
            std::mutex mutex;
            std::condition_variable cv;
            bool entered{false};
            bool open{false};
        };

        const auto hold_lane = [&](const fs::path& path) {
            auto gate = std::make_shared<Gate>();
            watcher.probe(
                path,
                [gate](const nordend::core::CancelToken& /*token*/) {
                    std::unique_lock lock{gate->mutex};
                    gate->entered = true;
                    gate->cv.notify_all();
                    gate->cv.wait(lock, [&] { return gate->open; });
                    return 0;
                },
                [](int) {});
            std::unique_lock lock{gate->mutex};
            gate->cv.wait(lock, [&] { return gate->entered; });
            return gate;
        };
        const auto release = [](const std::shared_ptr<Gate>& gate) {
            {
                const std::scoped_lock lock{gate->mutex};
                gate->open = true;
            }
            gate->cv.notify_all();
        };

        // User changes folder while the probe is waiting: the late reply does not switch tabs.
        auto gate = hold_lane(to);
        browser.show_operation_result({.folder = to, .names = {"a.txt"}, .started = {}});
        browser.open(other);
        release(gate);
        REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
        run_for(loop, 20ms);
        CHECK(browser.details().folder()->path() == other);
        CHECK(browser.tab_count() == 1);

        // Two clicks while the probe is held: only the second one takes effect.
        show(from);
        gate = hold_lane(to);
        browser.show_operation_result({.folder = to, .names = {"a.txt"}, .started = {}});
        browser.show_operation_result({.folder = other, .names = {"c.txt"}, .started = {}});
        release(gate);
        REQUIRE(run_until(loop, [&] {
            return browser.details().folder() && browser.details().folder()->path() == other &&
                   !browser.details().folder()->model().loading() && !browser.loading();
        }));
        run_for(loop, 20ms);
        CHECK(browser.details().folder()->path() == other);
        CHECK(browser.details().folder()->selected_names() == std::vector<std::string>{"c.txt"});
        CHECK(browser.tab_count() == 2);

        // Key press and pointer press while the probe is held cancel it.
        browser.close_tab(1);
        show(from);
        browser.details().folder()->select_name("a.txt");
        gate = hold_lane(to);
        browser.show_operation_result({.folder = to, .names = {"a.txt"}, .started = {}});
        nordend::ui::KeyEvent down;
        down.keysym = XKB_KEY_Down;
        browser.key(down, Browser::Clock::now());
        release(gate);
        REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
        run_for(loop, 20ms);
        CHECK(browser.details().folder()->path() == from);
        CHECK(browser.tab_count() == 1);
        CHECK(browser.details().folder()->selected_names() == std::vector<std::string>{"b.txt"});

        gate = hold_lane(to);
        browser.show_operation_result({.folder = to, .names = {"a.txt"}, .started = {}});
        browser.pointer({.kind = nordend::ui::PointerEvent::Kind::press,
                         .x = 10.0F,
                         .y = 10.0F,
                         .button = nordend::ui::PointerButton::left},
                        Browser::Clock::now());
        browser.pointer({.kind = nordend::ui::PointerEvent::Kind::release,
                         .x = 10.0F,
                         .y = 10.0F,
                         .button = nordend::ui::PointerButton::left},
                        Browser::Clock::now());
        release(gate);
        REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
        run_for(loop, 20ms);
        CHECK(browser.details().folder()->path() == from);
        CHECK(browser.tab_count() == 1);
        CHECK(browser.details().folder()->selected_names() == std::vector<std::string>{"b.txt"});
    }

    SUBCASE("untouched compress rename field allows switching, modified text keeps it") {
        copy("b.txt");
        REQUIRE(run_until(loop, idle));
        REQUIRE(reported.size() == 1);
        REQUIRE(reported.back().result.has_value());
        const Browser::OperationsDone::Result copied = *reported.back().result;

        show(from);
        browser.details().folder()->select_name("b.txt");
        browser.compress(false);
        REQUIRE(run_until(loop, [&] { return reported.size() == 2 && idle(); }));
        // Compress opens the inline rename field untouched: clicking shows the result.
        browser.show_operation_result(copied);
        REQUIRE(run_until(loop, [&] {
            return browser.details().folder() && browser.details().folder()->path() == to &&
                   !browser.details().folder()->model().loading() && !browser.loading();
        }));
        CHECK(browser.details().folder()->selected_names() == std::vector<std::string>{"b.txt"});
        CHECK(fs::exists(from / "b.zip"));

        // Reopen compress rename in from, edit its text, then click: no switch, name untouched.
        fs::remove(from / "b.zip");
        show(from);
        browser.details().folder()->select_name("b.txt");
        browser.compress(false);
        REQUIRE(run_until(loop, [&] { return reported.size() == 3 && idle(); }));
        nordend::ui::KeyEvent type_x;
        type_x.keysym = XKB_KEY_x;
        type_x.text = "x";
        CHECK(browser.key(type_x, Browser::Clock::now()));
        browser.show_operation_result(copied);
        REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
        run_for(loop, 20ms);
        CHECK(browser.details().folder()->path() == from);
        CHECK(fs::exists(from / "b.zip"));
        CHECK_FALSE(fs::exists(from / "x.zip"));
        nordend::ui::KeyEvent escape;
        escape.keysym = XKB_KEY_Escape;
        browser.key(escape, Browser::Clock::now());
    }

    SUBCASE("selection between two operations to the same folder does not block the result") {
        show(to);
        const std::shared_ptr<nordend::views::Folder> to_folder = browser.details().folder();
        browser.open_tab(from, true);
        REQUIRE(run_until(loop, [&] {
            return browser.details().folder() && browser.details().folder()->path() == from &&
                   !browser.details().folder()->model().loading();
        }));

        browser.details().folder()->select_name("a.txt");
        browser.take_selection(false);
        browser.select_tab(0);
        browser.paste();  // waits on conflict for a.txt
        REQUIRE(run_until(loop, [&] { return browser.conflict_dialog().is_open(); }));

        // User picks something in to before the second operation starts.
        to_folder->select_name("a.txt");

        browser.select_tab(1);
        browser.details().folder()->select_name("b.txt");
        browser.take_selection(false);
        browser.select_tab(0);
        browser.paste();
        browser.select_tab(1);

        nordend::ui::KeyEvent enter;
        enter.keysym = XKB_KEY_Return;
        CHECK(browser.key(enter, Browser::Clock::now()));
        REQUIRE(run_until(loop, idle));
        REQUIRE(reported.size() == 1);
        REQUIRE(reported.front().result.has_value());
        REQUIRE(run_until(loop, [&] {
            const auto& entries = to_folder->entries();
            return std::ranges::any_of(entries,
                                       [](const auto& e) { return e.name == "a 2.txt"; }) &&
                   std::ranges::any_of(entries, [](const auto& e) { return e.name == "b.txt"; });
        }));

        browser.show_operation_result(*reported.front().result);
        REQUIRE(run_until(loop, [&] {
            return browser.details().folder() && browser.details().folder()->path() == to &&
                   !browser.loading();
        }));
        CHECK(browser.tab_count() == 2);
        CHECK(to_folder->selected_names() == std::vector<std::string>{"a 2.txt", "b.txt"});
    }

    SUBCASE("errored open tab reloads and selects the arrived item on click") {
        copy("b.txt");
        REQUIRE(run_until(loop, idle));
        REQUIRE(reported.size() == 1);
        REQUIRE(reported.back().result.has_value());
        const Browser::OperationsDone::Result copied = *reported.back().result;

        browser.details().folder()->mark_disconnected("Disconnected");
        REQUIRE(browser.details().folder()->model().error());
        REQUIRE(browser.details().folder()->entries().empty());

        browser.open_tab(from, true);
        REQUIRE(run_until(loop, [&] {
            return browser.details().folder() && browser.details().folder()->path() == from &&
                   !browser.details().folder()->model().loading();
        }));
        REQUIRE(browser.tab_count() == 2);

        browser.show_operation_result(copied);
        REQUIRE(run_until(loop, [&] {
            return browser.details().folder() && browser.details().folder()->path() == to &&
                   !browser.details().folder()->model().loading() && !browser.loading();
        }));
        CHECK(browser.tab_count() == 2);
        CHECK_FALSE(browser.details().folder()->model().error());
        CHECK(browser.details().folder()->selected_names() == std::vector<std::string>{"b.txt"});
    }

    SUBCASE("show_operation_result tells an unreadable folder from a missing one") {
        show(from);
        REQUIRE(browser.tab_count() == 1);

        browser.show_operation_result(
            {.folder = dir.path / "gone", .names = {"x.txt"}, .started = {}});
        REQUIRE(run_until(loop, [&] { return browser.status_bar().message().contains("gone"); }));
        CHECK(browser.status_bar().message() == "gone no longer exists");
        CHECK(browser.tab_count() == 1);

        const fs::path loop_link = dir.path / "loop";
        fs::create_symlink("loop", loop_link);
        browser.show_operation_result({.folder = loop_link, .names = {"x.txt"}, .started = {}});
        REQUIRE(run_until(loop, [&] { return browser.status_bar().message().contains("loop"); }));
        CHECK(browser.status_bar().message().starts_with("“loop” could not be read: "));
        CHECK(browser.tab_count() == 1);

        if (::geteuid() != 0) {
            const fs::path locked = dir.path / "locked";
            const fs::path sub = locked / "sub";
            fs::create_directories(sub);

            struct RestoreMode {
                fs::path path;

                ~RestoreMode() { static_cast<void>(::chmod(path.c_str(), 0755)); }
            };

            const RestoreMode restore{locked};
            REQUIRE(::chmod(locked.c_str(), 0000) == 0);

            browser.show_operation_result({.folder = sub, .names = {"x.txt"}, .started = {}});
            REQUIRE(
                run_until(loop, [&] { return browser.status_bar().message().contains("sub"); }));
            CHECK(browser.status_bar().message().starts_with("“sub” could not be read: "));
            CHECK(browser.tab_count() == 1);
        }
    }

    SUBCASE("cancelled: nothing") {
        copy("a.txt");
        REQUIRE(run_until(loop, [&] { return browser.conflict_dialog().is_open(); }));
        browser.cancel_transfer();
        REQUIRE(run_until(loop, idle));
        CHECK(reported.empty());
    }

    SUBCASE("done with a warning") {
        std::ofstream{from / "empty.jpg"};
        const fs::path table = dir.path / "mountinfo";
        std::ofstream{table} << std::format(
            "42 1 0:999 / {} rw - fuse.simple-mtpfs simple-mtpfs rw\n", from.string());
        browser.set_mountinfo(table);
        copy("empty.jpg");
        REQUIRE(run_until(loop, idle));
        REQUIRE(reported.size() == 1);
        CHECK(reported.front().problems);
        browser.open_operations();
        const auto& recent = browser.operations_panel().snapshot().recent;
        REQUIRE(recent.size() == 1);
        CHECK(recent.front().status.contains("empty.jpg"));
    }

    SUBCASE("failed") {
        show(from);
        browser.details().folder()->select_name("b.txt");
        browser.take_selection(false);
        show(to);
        fs::remove(from / "b.txt");
        browser.paste();
        REQUIRE(run_until(loop, idle));
        REQUIRE(reported.size() == 1);
        CHECK(reported.front().count == 1);
        CHECK(reported.front().problems);
    }
}
