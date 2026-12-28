// The sleep lock held while transfers run: a private dbus-daemon and a logind of our own, never the
// system's.

#include <array>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <fcntl.h>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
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

#include <doctest/doctest.h>

#include "nordend/core/event_loop.hpp"
#include "nordend/core/worker_pool.hpp"
#include "nordend/fs/transfer.hpp"
#include "nordend/fs/transfer_queue.hpp"
#include "nordend/platform/dbus/address.hpp"
#include "nordend/platform/dbus/connection.hpp"
#include "nordend/platform/dbus/object_server.hpp"
#include "nordend/platform/dbus/reader.hpp"
#include "nordend/platform/dbus/unique_fd.hpp"
#include "nordend/platform/dbus/writer.hpp"
#include "nordend/platform/dbus_loop.hpp"
#include "nordend/platform/sleep_inhibitor.hpp"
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
using nordend::platform::SleepInhibitor;
using nordend::test::PrivateBus;
using nordend::test::TempDir;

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
