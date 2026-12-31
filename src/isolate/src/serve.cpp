#include "serve.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <malloc.h>
#include <poll.h>
#include <string>
#include <string_view>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

#include "sandbox.hpp"
#include "warm_up.hpp"

namespace nordend::isolate {
namespace {

constexpr int kTrimAfterMs = 1000;

// The free memory at the top of malloc's arenas back to the system: glibc keeps it, musl's
// mallocng gives it back by itself.
void give_back() {
#ifdef __GLIBC__
    ::malloc_trim(0);
#endif
}

// A memfd holding bytes, for the warm-up; -1 on an error.
int memfd_of(const WarmUpPicture& file) {
    const int fd = ::memfd_create(file.name, MFD_CLOEXEC);
    if (fd >= 0 && ::write(fd, file.data, file.size) != static_cast<ssize_t>(file.size)) {
        ::close(fd);
        return -1;
    }
    return fd;
}

bool debug_log() {
    const char* level = std::getenv("NORDEND_LOG");  // NOLINT(concurrency-mt-unsafe): one thread
    return level != nullptr &&
           (std::string_view{level} == "debug" || std::string_view{level} == "trace");
}

bool trace_log() {
    const char* level = std::getenv("NORDEND_LOG");  // NOLINT(concurrency-mt-unsafe): one thread
    return level != nullptr && std::string_view{level} == "trace";
}

// The next process starts with a copy of this one's memory: nothing of a file may stay in it.
void wipe(protocol::Packet& packet) { ::explicit_bzero(packet.bytes.data(), packet.bytes.size()); }

// The request answered by a process of its own, ended after its one answer: a file that takes it
// over sees no other file and answers for none. False when there was no answer.
bool answer_apart(int socket, const protocol::Packet& packet, Answer answer, int traced, pid_t self,
                  Unexpected unexpected, Threads threads) {
    std::array<int, 2> ends{-1, -1};
    if (::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, ends.data()) != 0) {
        return false;
    }
    const pid_t child = ::fork();
    if (child == 0) {
        ::close(socket);
        ::close(ends[0]);
        const bool ready = ::prctl(PR_SET_PDEATHSIG, SIGKILL) == 0 && ::getppid() == self &&
                           narrow_sandbox(unexpected, threads);
        ::_exit(ready && answer(ends[1], packet, traced) ? 0 : 1);
    }
    ::close(ends[1]);
    bool answered = false;
    if (child > 0) {
        // Nordend's end is watched too: without Nordend nobody waits for the answer.
        std::array<pollfd, 2> watched{{{.fd = ends[0], .events = POLLIN, .revents = 0},
                                       {.fd = socket, .events = 0, .revents = 0}}};
        while (::poll(watched.data(), watched.size(), -1) < 0 && errno == EINTR) {
        }
        protocol::Packet reply;
        if (watched[0].revents != 0 && protocol::receive_packet(ends[0], reply)) {
            const std::size_t fds = reply.fds[0] >= 0 ? 1 : 0;
            answered = protocol::send_packet(socket, std::span{reply.bytes}.first(reply.length),
                                             std::span<const int>{reply.fds}.first(fds));
            reply.close_fds();
        }
        wipe(reply);
        ::kill(child, SIGKILL);
        while (::waitpid(child, nullptr, 0) < 0 && errno == EINTR) {
        }
    }
    ::close(ends[0]);
    return answered;
}

}  // namespace

int sealed_memfd(const char* name, std::span<const std::byte> bytes) {
    const int fd = ::memfd_create(name, MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (fd < 0) {
        return -1;
    }
    const std::byte* from = bytes.data();
    std::size_t left = bytes.size();
    while (left > 0) {
        const ssize_t wrote = ::write(fd, from, left);
        if (wrote < 0 && errno == EINTR) {
            continue;
        }
        if (wrote <= 0) {
            ::close(fd);
            return -1;
        }
        from += wrote;
        left -= static_cast<std::size_t>(wrote);
    }
    if (::fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE | F_SEAL_SEAL) != 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

void answer_picture(int socket, int file, const protocol::Request& request, MakePicture make,
                    int traced) {
    using Clock = std::chrono::steady_clock;
    const Clock::time_point started = Clock::now();
    const picture::Loaded loaded = make(file, request.max_width, request.max_height);
    const Clock::time_point made = Clock::now();
    protocol::Response response;
    response.failure = static_cast<std::uint8_t>(loaded.failure);
    response.from_preview = loaded.from_preview ? 1 : 0;
    response.full_width = loaded.full_width;
    response.full_height = loaded.full_height;
    response.shown_width = loaded.shown_width;
    response.shown_height = loaded.shown_height;
    int pixels = -1;
    if (loaded.failure == picture::Failure::none) {
        pixels = sealed_memfd("nordend-picture", std::as_bytes(std::span{loaded.image.rgba}));
        if (pixels < 0) {
            response.failure = static_cast<std::uint8_t>(picture::Failure::unavailable);
        } else {
            response.width = loaded.image.width;
            response.height = loaded.image.height;
        }
    }
    const std::string_view detail =
        std::string_view{loaded.specimen_caption.empty() ? loaded.detail : loaded.specimen_caption}
            .substr(0, protocol::kMaxDetail);
    response.detail_length = static_cast<std::uint16_t>(detail.size());
    std::array<std::byte, sizeof(protocol::Response) + protocol::kMaxDetail> bytes{};
    std::memcpy(bytes.data(), &response, sizeof(response));
    std::memcpy(bytes.data() + sizeof(response), detail.data(), detail.size());
    const Clock::time_point written = Clock::now();
    if (traced != 0) {  // before the answer: this process is ended after it
        const auto ms = [](Clock::time_point from, Clock::time_point to) {
            return std::chrono::duration<double, std::milli>(to - from).count();
        };
        const picture::Loaded::Stages& stages = loaded.stages;
        std::fprintf(stderr,
                     "%s %d: picture %ux%u from %ux%u in %.1f ms: preview %.1f, "
                     "decode %.1f, scale %.1f, turn %.1f, memfd %.1f\n",
                     program_invocation_short_name, traced, loaded.image.width, loaded.image.height,
                     stages.decoded_width, stages.decoded_height, ms(started, written),
                     static_cast<double>(stages.preview_ms), static_cast<double>(stages.decode_ms),
                     static_cast<double>(stages.scale_ms), static_cast<double>(stages.turn_ms),
                     ms(made, written));
    }
    const std::array<int, 1> fds{pixels};
    static_cast<void>(
        protocol::send_packet(socket, std::span{bytes}.first(sizeof(response) + detail.size()),
                              pixels >= 0 ? std::span<const int>{fds} : std::span<const int>{}));
    if (pixels >= 0) {
        ::close(pixels);
    }
}

void answer_photo_info(int socket, const picture::PhotoInfo& info) {
    const std::vector<std::byte> bytes = protocol::encode_info(info);
    static_cast<void>(protocol::send_packet(socket, bytes));
}

void warm_up_pictures(MakePicture make, ReadInfo info, std::string_view photo) {
    for (std::size_t i = 0; i < kWarmUpCount; ++i) {
        const WarmUpPicture& file = kWarmUp[i];  // NOLINT: generated array
        const int fd = memfd_of(file);
        if (fd < 0) {
            continue;
        }
        static_cast<void>(make(fd, 64, 64));
        if (photo == file.name) {
            static_cast<void>(info(fd));
        }
        ::close(fd);
    }
}

int serve(int argc, char** argv, const Engine& engine) {
    int idle_ms = 30'000;
    for (int i = 1; i + 1 < argc; ++i) {
        const std::string_view arg{
            argv[i]};  // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic)
        if (arg == "--idle-ms") {
            const std::string_view value{
                argv[i + 1]};  // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic)
            std::from_chars(value.data(), value.data() + value.size(), idle_ms);
        }
    }
    // When Nordend goes away its end of the socket closes, and the helper leaves at its next
    // read. (Not PR_SET_PDEATHSIG: that follows the thread that started the helper, and
    // Nordend's threads come and go.)
    std::signal(SIGPIPE, SIG_IGN);  // NOLINT(cert-err33-c): nothing to check

    const pid_t pid = ::getpid();  // asked now: getpid is not allowed in the cage
    const int traced = trace_log() ? static_cast<int>(pid) : 0;
    engine.warm_up();
    give_back();
    const char* report = std::getenv("NORDEND_SANDBOX_REPORT");  // NOLINT(concurrency-mt-unsafe)
    const bool reporting = report != nullptr && std::string_view{report} == "1";
    const Unexpected unexpected = reporting ? Unexpected::report : Unexpected::kill;
    const Threads threads = engine.threads ? Threads::same_process : Threads::none;
    const SandboxStatus sandbox = enter_sandbox(unexpected, Processes::one_a_file, threads);
    if (!sandbox.seccomp) {
        std::fprintf(stderr, "%s: sandbox could not be set up: %s\n", program_invocation_short_name,
                     sandbox.error.c_str());
        return protocol::kSandboxFailedExit;
    }
    if (debug_log()) {
        std::fprintf(stderr, "%s %d: seccomp on, landlock %s, limits %s\n",
                     program_invocation_short_name, static_cast<int>(pid),
                     sandbox.landlock_abi > 0
                         ? ("ABI " + std::to_string(sandbox.landlock_abi)).c_str()
                         : "not available",
                     sandbox.limited ? "set" : "not set");
    }
    const int socket = protocol::kSocketFd;
    protocol::Packet packet;
    bool apart = true;  // each file read by a process of its own
    // Reading an archive's entries itself, the helper gives memory back once a second passes
    // without another; then it waits out the rest of its idle time and leaves.
    bool holding = false;
    int idle_left = idle_ms;  // until it leaves, counted from the last picture
    while (true) {
        const int wait_ms = holding ? std::min(kTrimAfterMs, idle_left) : idle_left;
        pollfd watched{.fd = socket, .events = POLLIN, .revents = 0};
        const int ready = ::poll(&watched, 1, wait_ms);
        if (ready < 0 && errno == EINTR) {
            continue;
        }
        if (ready == 0 && holding) {
            engine.forget();  // a second without a read: the extraction is over
            give_back();
            holding = false;
            idle_left = std::max(idle_left - wait_ms, 0);
            continue;
        }
        if (ready == 0) {
            const protocol::Request goodbye{.magic = protocol::kGoodbyeMagic};
            static_cast<void>(protocol::send_packet(socket, std::as_bytes(std::span{&goodbye, 1})));
            return 0;
        }
        if (!protocol::receive_packet(socket, packet)) {
            return 0;  // Nordend closed the socket
        }
        if (apart && engine.keeps != nullptr && engine.keeps(packet)) {
            // The entries of one archive, each going on from the last: this helper reads them
            // itself, and Nordend ends it after them.
            if (!narrow_sandbox(unexpected, threads)) {
                packet.close_fds();
                return 1;
            }
            apart = false;
        }
        const bool answered =
            apart ? answer_apart(socket, packet, engine.answer, traced, pid, unexpected, threads)
                  : engine.answer(socket, packet, traced);
        holding = !apart;
        packet.close_fds();
        wipe(packet);
        if (!answered) {
            return 1;
        }
        idle_left = idle_ms;
    }
}

}  // namespace nordend::isolate
