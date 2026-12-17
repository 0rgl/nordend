#pragma once

#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <poll.h>
#include <spawn.h>
#include <string>
#include <sys/wait.h>
#include <system_error>
#include <unistd.h>
#include <vector>

#include <doctest/doctest.h>

extern char** environ;  // NOLINT(readability-redundant-declaration): for posix_spawnp

namespace nordend::test {

// A private dbus-daemon listening on socket, or none when dbus-daemon is not installed. Ready once
// it is made: the daemon prints its address (--print-address) only when it accepts connections;
// the socket's file is there earlier, between bind() and listen(). An installed daemon that does
// not get there fails the test, so the tests that need it never skip quietly.
class PrivateBus {
public:
    explicit PrivateBus(const std::filesystem::path& socket)
        : config_path_{socket.string() + ".conf"} {
        // Use a minimal config without <standard_session_servicedirs/> so tests never
        // D-Bus-activate real host services (such as xdg-desktop-portal) onto the private bus.
        {
            std::ofstream out{config_path_};
            out << "<!DOCTYPE busconfig PUBLIC \"-//freedesktop//DTD D-Bus Bus Configuration "
                   "1.0//EN\"\n"
                   " \"http://www.freedesktop.org/standards/dbus/1.0/busconfig.dtd\">\n"
                   "<busconfig>\n"
                   "  <type>session</type>\n"
                   "  <auth>EXTERNAL</auth>\n"
                   "  <listen>unix:tmpdir=/tmp</listen>\n"
                   "  <policy context=\"default\">\n"
                   "    <allow send_destination=\"*\" eavesdrop=\"true\"/>\n"
                   "    <allow eavesdrop=\"true\"/>\n"
                   "    <allow own=\"*\"/>\n"
                   "  </policy>\n"
                   "</busconfig>\n";
            REQUIRE(out.good());
        }
        std::array<int, 2> pipe{-1, -1};
        REQUIRE(pipe2(pipe.data(), O_CLOEXEC) == 0);
        const auto [reader, writer] = pipe;
        // The address on a descriptor of its own: stdout stays /dev/null, as GLib's GTestDBus.
        const int target = writer == kAddressFd ? kAddressFd + 1 : kAddressFd;
        std::vector<std::string> args{"dbus-daemon", "--config-file=" + config_path_.string(),
                                      "--nofork", "--print-address=" + std::to_string(target),
                                      "--address=unix:path=" + socket.string()};
        std::vector<char*> argv;
        argv.reserve(args.size() + 1);
        for (std::string& arg : args) {
            argv.push_back(arg.data());
        }
        argv.push_back(nullptr);
        posix_spawn_file_actions_t actions{};
        posix_spawn_file_actions_init(&actions);
        posix_spawn_file_actions_adddup2(&actions, writer, target);
        posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
        posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
        const int spawned =
            posix_spawnp(&pid_, "dbus-daemon", &actions, nullptr, argv.data(), environ);
        posix_spawn_file_actions_destroy(&actions);
        close(writer);
        if (spawned != 0) {
            pid_ = -1;
            CHECK_MESSAGE(spawned == ENOENT, "dbus-daemon could not start: " << spawned);
        } else if (!printed_address(reader)) {
            kill();
            FAIL_CHECK("dbus-daemon gave no address in " << kReady.count() << " s");
        }
        close(reader);
    }

    ~PrivateBus() {
        kill();
        if (!config_path_.empty()) {
            std::error_code ignored;
            std::filesystem::remove(config_path_, ignored);
        }
    }

    PrivateBus(const PrivateBus&) = delete;
    PrivateBus& operator=(const PrivateBus&) = delete;
    PrivateBus(PrivateBus&&) = delete;
    PrivateBus& operator=(PrivateBus&&) = delete;

    [[nodiscard]] bool running() const { return pid_ > 0; }

    void kill() {
        if (pid_ > 0) {
            ::kill(pid_, SIGKILL);
            int status = 0;
            while (waitpid(pid_, &status, 0) < 0 && errno == EINTR) {
            }
            pid_ = -1;
        }
    }

private:
    static constexpr int kAddressFd = 3;
    static constexpr std::chrono::seconds kReady{30};  // the sanitizer builds start it slowly

    // A line from the daemon in time; it ending, or hanging, is no bus.
    static bool printed_address(int reader) {
        using Clock = std::chrono::steady_clock;
        const Clock::time_point deadline = Clock::now() + kReady;
        std::string line;
        while (!line.ends_with('\n')) {
            const auto left =
                std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now()).count();
            if (left <= 0) {
                return false;
            }
            pollfd ready{.fd = reader, .events = POLLIN, .revents = 0};
            const int polled = poll(&ready, 1, static_cast<int>(left));
            if (polled < 0 && errno != EINTR) {
                return false;
            }
            if (polled <= 0) {
                continue;
            }
            std::array<char, 256> buffer{};
            const ssize_t got = read(reader, buffer.data(), buffer.size());
            if (got == 0 || (got < 0 && errno != EINTR)) {
                return false;
            }
            if (got > 0) {
                line.append(buffer.data(), static_cast<std::size_t>(got));
            }
        }
        return line.starts_with("unix:");
    }

    pid_t pid_{-1};
    std::filesystem::path config_path_;
};

}  // namespace nordend::test
