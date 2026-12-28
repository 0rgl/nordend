// nordend-preview: Nordend's preview helper (ROADMAP 2b). Started by Nordend with a socket on
// descriptor 3, never by hand: the base engine (data/engines/base.toml). It reads files only
// through the descriptors Nordend sends, turns them into pictures (the image family), texts
// (the text family) or archive listings (the archive family), and answers with the pixels, the
// lines or the entries in a sealed memfd; an archive entry's bytes go to a descriptor Nordend
// sends with the archive's. Each file is read by a process of its own, forked from this one, which
// reads none: a file that takes over its reader sees no other file. It leaves after
// --idle-ms without work (a goodbye first), or when Nordend closes the socket.

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <malloc.h>
#include <optional>
#include <poll.h>
#include <span>
#include <string>
#include <string_view>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

#include "nordend/archive/archive.hpp"
#include "nordend/core/i18n.hpp"
#include "nordend/formats/archive/archive.hpp"
#include "nordend/formats/document/document.hpp"
#include "nordend/formats/document/pdf.hpp"
#include "nordend/formats/font.hpp"
#include "nordend/formats/formats.hpp"
#include "nordend/formats/text/markdown.hpp"
#include "nordend/formats/text/read.hpp"
#include "nordend/formats/text/syntax.hpp"
#include "nordend/picture/load.hpp"
#include "protocol.hpp"
#include "sandbox.hpp"
#include "warm_up.hpp"

namespace isolate = nordend::isolate;
namespace protocol = nordend::isolate::protocol;
namespace picture = nordend::picture;

namespace {

constexpr int kTrimAfterMs = 1000;

// The free memory at the top of malloc's arenas back to the system: glibc keeps it, musl's
// mallocng gives it back by itself.
void give_back() {
#ifdef __GLIBC__
    ::malloc_trim(0);
#endif
}

// A memfd holding bytes, sealed so that neither side can change its size; -1 on an error.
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

// traced: this helper's pid, to write where the picture's time went on stderr
// (NORDEND_LOG=trace); 0 when not tracing.
void answer_picture(int socket, int file, const protocol::Request& request, int traced) {
    using Clock = std::chrono::steady_clock;
    const Clock::time_point started = Clock::now();
    const picture::Loaded loaded =
        request.kind == protocol::Kind::font
            ? nordend::formats::font_specimen(file, request.max_width, request.max_height)
            : nordend::formats::make_picture(file, request.max_width, request.max_height);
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
                     "nordend-preview %d: picture %ux%u from %ux%u in %.1f ms: preview %.1f, "
                     "decode %.1f, scale %.1f, turn %.1f, memfd %.1f\n",
                     traced, loaded.image.width, loaded.image.height, stages.decoded_width,
                     stages.decoded_height, ms(started, written),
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

void answer_text(int socket, int file, const protocol::TextAsk& ask) {
    nordend::text::Loaded loaded;
    if (nordend::formats::document::handles(ask.name, ask.mime)) {
        loaded = nordend::formats::document::read(file, ask.name, ask.mime, ask.limits);
    } else {
        loaded = nordend::formats::text::read(file, ask.limits);
        if (loaded.failure == nordend::text::Failure::none) {
            nordend::formats::text::colour(loaded.text, ask.name, ask.mime);
            if (ask.limits.markdown && loaded.text.language == "Markdown") {
                loaded.text.markdown = nordend::formats::text::parse_markdown(loaded.text.lines);
            }
        }
    }
    protocol::TextResponse response;
    response.failure = static_cast<std::uint8_t>(loaded.failure);
    response.encoding = static_cast<std::uint8_t>(loaded.text.encoding);
    response.truncated = loaded.text.truncated ? 1 : 0;
    response.crlf = loaded.text.crlf ? 1 : 0;
    response.tail = loaded.text.tail ? 1 : 0;
    response.extracted = loaded.text.extracted ? 1 : 0;
    std::string_view language;
    int payload = -1;
    if (loaded.failure == nordend::text::Failure::none) {
        language = std::string_view{loaded.text.language}.substr(0, protocol::kMaxField);
        std::uint32_t text_bytes = 0;
        std::uint32_t spans = 0;
        std::uint32_t headings = 0;
        std::vector<std::byte> all =
            protocol::encode_text_payload(loaded.text, text_bytes, spans, headings);
        std::uint32_t markdown_bytes = 0;
        if (loaded.text.markdown) {
            const std::vector<std::byte> md =
                protocol::encode_markdown_payload(*loaded.text.markdown);
            if (md.size() <= nordend::text::kMaxMarkdownPayloadBytes) {
                markdown_bytes = static_cast<std::uint32_t>(md.size());
                all.insert(all.end(), md.begin(), md.end());
            }
        }
        payload = all.empty() ? -1 : sealed_memfd("nordend-text", all);
        if (!all.empty() && payload < 0) {
            response.failure = static_cast<std::uint8_t>(nordend::text::Failure::unreadable);
            language = {};
        } else {
            response.lines = static_cast<std::uint32_t>(loaded.text.lines.size());
            response.bytes = text_bytes;
            response.spans = spans;
            response.headings = headings;
            response.markdown_bytes = markdown_bytes;
        }
    }
    const std::string_view detail = std::string_view{loaded.detail}.substr(0, protocol::kMaxDetail);
    response.detail_length = static_cast<std::uint16_t>(detail.size());
    response.language_length = static_cast<std::uint8_t>(language.size());
    std::array<std::byte,
               sizeof(protocol::TextResponse) + protocol::kMaxDetail + protocol::kMaxField>
        bytes{};
    std::memcpy(bytes.data(), &response, sizeof(response));
    // std::ranges::copy, not memcpy: an empty string_view's data() may be null, and memcpy from
    // null is undefined even for zero bytes.
    std::ranges::copy(std::as_bytes(std::span{detail}), bytes.begin() + sizeof(response));
    std::ranges::copy(
        std::as_bytes(std::span{language}),
        bytes.begin() + static_cast<std::ptrdiff_t>(sizeof(response) + detail.size()));
    const std::array<int, 1> fds{payload};
    static_cast<void>(protocol::send_packet(
        socket, std::span{bytes}.first(sizeof(response) + detail.size() + language.size()),
        payload >= 0 ? std::span<const int>{fds} : std::span<const int>{}));
    if (payload >= 0) {
        ::close(payload);
    }
}

void answer_archive_list(int socket, int file, const nordend::archive::Limits& limits) {
    nordend::archive::Listing listing = nordend::formats::archive::list(file, limits);
    std::vector<std::byte> payload = protocol::encode_archive_payload(listing.entries);
    if (payload.size() > protocol::kMaxArchivePayload) {
        listing.failure = nordend::archive::Failure::too_large;
        listing.detail = nordend::core::translatable("its list is too large");
        listing.entries.clear();
        payload.clear();
    }
    protocol::ArchiveListResponse response;
    response.failure = static_cast<std::uint8_t>(listing.failure);
    response.format = static_cast<std::uint8_t>(listing.format);
    int entries = -1;
    if (!payload.empty()) {
        entries = sealed_memfd("nordend-archive", payload);
        if (entries < 0) {
            response.failure = static_cast<std::uint8_t>(nordend::archive::Failure::unreadable);
            listing.detail = nordend::core::translatable("out of memory");
        } else {
            response.entries = static_cast<std::uint32_t>(listing.entries.size());
            response.payload_bytes = static_cast<std::uint32_t>(payload.size());
        }
    }
    const std::string_view detail =
        std::string_view{listing.detail}.substr(0, protocol::kMaxDetail);
    response.detail_length = static_cast<std::uint16_t>(detail.size());
    std::array<std::byte, sizeof(response) + protocol::kMaxDetail> bytes{};
    std::memcpy(bytes.data(), &response, sizeof(response));
    std::ranges::copy(std::as_bytes(std::span{detail}), bytes.begin() + sizeof(response));
    const std::array<int, 1> fds{entries};
    static_cast<void>(
        protocol::send_packet(socket, std::span{bytes}.first(sizeof(response) + detail.size()),
                              entries >= 0 ? std::span<const int>{fds} : std::span<const int>{}));
    if (entries >= 0) {
        ::close(entries);
    }
}

// Entries asked for one after the other (extracting) go on from where the last one stopped.
nordend::formats::archive::Sequence& sequence() {
    static nordend::formats::archive::Sequence kept;
    return kept;
}

void answer_archive_read(int socket, int file, int out, const protocol::ArchiveReadRequest& ask) {
    nordend::archive::Format format{};
    const std::optional<nordend::archive::Entry> entry = protocol::decode_archive_read(ask, format);
    nordend::archive::Read read;
    if (entry) {
        read = sequence().read(file, format, *entry, out, ask.max_bytes);
    } else {
        read.failure = nordend::archive::Failure::unreadable;
        read.detail = nordend::core::translatable("not an entry");
    }
    protocol::ArchiveReadResponse response;
    response.failure = static_cast<std::uint8_t>(read.failure);
    response.bytes = read.bytes;
    const std::string_view detail = std::string_view{read.detail}.substr(0, protocol::kMaxDetail);
    response.detail_length = static_cast<std::uint16_t>(detail.size());
    std::array<std::byte, sizeof(response) + protocol::kMaxDetail> bytes{};
    std::memcpy(bytes.data(), &response, sizeof(response));
    std::ranges::copy(std::as_bytes(std::span{detail}), bytes.begin() + sizeof(response));
    static_cast<void>(
        protocol::send_packet(socket, std::span{bytes}.first(sizeof(response) + detail.size())));
}

void answer_photo_info(int socket, int file) {
    const std::vector<std::byte> bytes = protocol::encode_info(nordend::formats::photo_info(file));
    static_cast<void>(protocol::send_packet(socket, bytes));
}

void answer_pdf_info(int socket, int file) {
    const std::vector<std::byte> bytes =
        protocol::encode_pdf_info(nordend::formats::document::read_pdf_info(file));
    static_cast<void>(protocol::send_packet(socket, bytes));
}

// A memfd holding bytes, for the warm-up; -1 on an error.
int memfd_of(const isolate::WarmUpPicture& file) {
    const int fd = ::memfd_create(file.name, MFD_CLOEXEC);
    if (fd >= 0 && ::write(fd, file.data, file.size) != static_cast<ssize_t>(file.size)) {
        ::close(fd);
        return -1;
    }
    return fd;
}

// Each kind of picture once, from a memfd, before the cage closes: whatever the libraries load
// on first use (libjxl's tables...) is loaded now. And one photo's information.
void warm_up() {
    const isolate::WarmUpPicture* photo = nullptr;
    for (std::size_t i = 0; i < isolate::kWarmUpCount; ++i) {
        const isolate::WarmUpPicture& file = isolate::kWarmUp[i];  // NOLINT: generated array
        if (std::string_view{file.name} == "shot.jpg") {
            photo = &file;
        }
        const int fd = memfd_of(file);
        if (fd >= 0) {
            static_cast<void>(nordend::formats::make_picture(fd, 64, 64));
            ::close(fd);
        }
    }
    if (photo != nullptr) {
        const int fd = memfd_of(*photo);
        if (fd >= 0) {
            static_cast<void>(nordend::formats::photo_info(fd));
            ::close(fd);
        }
    }
    give_back();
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

// One request answered on socket; false when it is not one.
bool answer(int socket, const protocol::Packet& packet, int traced) {
    // Its magic and kind first, then the whole request for that kind.
    std::uint32_t magic = 0;
    protocol::Kind kind{};
    const int file = packet.fds[0];
    if (packet.length < sizeof(magic) + sizeof(kind) || file < 0) {
        return false;  // not Nordend talking
    }
    std::memcpy(&magic, packet.bytes.data(), sizeof(magic));
    std::memcpy(&kind, packet.bytes.data() + sizeof(magic), sizeof(kind));
    const std::span<const std::byte> bytes = std::span{packet.bytes}.first(packet.length);
    protocol::Request request;
    bool understood = magic == protocol::kRequestMagic;
    if (understood && kind == protocol::Kind::archive_list &&
        packet.length == sizeof(protocol::ArchiveListRequest)) {
        protocol::ArchiveListRequest ask;
        std::memcpy(&ask, packet.bytes.data(), sizeof(ask));
        const nordend::archive::Limits most;
        understood = ask.max_entries > 0 && ask.max_entries <= most.max_entries &&
                     ask.max_path_bytes > 0 && ask.max_path_bytes <= most.max_path_bytes;
        if (understood) {
            answer_archive_list(
                socket, file,
                {.max_entries = ask.max_entries, .max_path_bytes = ask.max_path_bytes});
        }
    } else if (understood && kind == protocol::Kind::archive_read &&
               packet.length == sizeof(protocol::ArchiveReadRequest) && packet.fds[1] >= 0) {
        protocol::ArchiveReadRequest ask;
        std::memcpy(&ask, packet.bytes.data(), sizeof(ask));
        answer_archive_read(socket, file, packet.fds[1], ask);
    } else if (understood && kind == protocol::Kind::text) {
        const std::optional<protocol::TextAsk> ask = protocol::decode_text_request(bytes);
        understood = ask.has_value();
        if (ask) {
            answer_text(socket, file, *ask);
        }
    } else if (understood && packet.length == sizeof(request)) {
        std::memcpy(&request, packet.bytes.data(), sizeof(request));
        if (request.kind == protocol::Kind::photo_info) {
            answer_photo_info(socket, file);
        } else if (request.kind == protocol::Kind::pdf_info) {
            answer_pdf_info(socket, file);
        } else if (request.kind == protocol::Kind::picture ||
                   request.kind == protocol::Kind::font) {
            answer_picture(socket, file, request, traced);
        } else {
            understood = false;
        }
    } else {
        understood = false;
    }
    return understood;
}

bool reads_entry(const protocol::Packet& packet) {
    protocol::Kind kind{};
    if (packet.length < sizeof(std::uint32_t) + sizeof(kind)) {
        return false;
    }
    std::memcpy(&kind, packet.bytes.data() + sizeof(std::uint32_t), sizeof(kind));
    return kind == protocol::Kind::archive_read;
}

// The next process starts with a copy of this one's memory: nothing of a file may stay in it.
void wipe(protocol::Packet& packet) { ::explicit_bzero(packet.bytes.data(), packet.bytes.size()); }

// The request answered by a process of its own, ended after its one answer: a file that takes it
// over sees no other file and answers for none. False when there was no answer.
bool answer_apart(int socket, const protocol::Packet& packet, int traced, pid_t self,
                  isolate::Unexpected unexpected) {
    std::array<int, 2> ends{-1, -1};
    if (::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, ends.data()) != 0) {
        return false;
    }
    const pid_t child = ::fork();
    if (child == 0) {
        ::close(socket);
        ::close(ends[0]);
        const bool ready = ::prctl(PR_SET_PDEATHSIG, SIGKILL) == 0 && ::getppid() == self &&
                           isolate::narrow_sandbox(unexpected);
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

int main(int argc, char** argv) {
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
    warm_up();
    const char* report = std::getenv("NORDEND_SANDBOX_REPORT");  // NOLINT(concurrency-mt-unsafe)
    const bool reporting = report != nullptr && std::string_view{report} == "1";
    const isolate::Unexpected unexpected =
        reporting ? isolate::Unexpected::report : isolate::Unexpected::kill;
    const isolate::SandboxStatus sandbox =
        isolate::enter_sandbox(unexpected, isolate::Processes::one_a_file);
    if (!sandbox.seccomp) {
        std::fprintf(stderr, "nordend-preview: sandbox could not be set up: %s\n",
                     sandbox.error.c_str());
        return protocol::kSandboxFailedExit;
    }
    if (debug_log()) {
        std::fprintf(stderr, "nordend-preview %d: seccomp on, landlock %s, limits %s\n",
                     static_cast<int>(pid),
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
            sequence().forget();  // a second without a read: the extraction is over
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
        if (apart && reads_entry(packet)) {
            // The entries of one archive, each going on from the last: this helper reads them
            // itself, and Nordend ends it after them.
            if (!isolate::narrow_sandbox(unexpected)) {
                packet.close_fds();
                return 1;
            }
            apart = false;
        }
        const bool answered = apart ? answer_apart(socket, packet, traced, pid, unexpected)
                                    : answer(socket, packet, traced);
        holding = !apart;
        packet.close_fds();
        wipe(packet);
        if (!answered) {
            return 1;
        }
        idle_left = idle_ms;
    }
}
