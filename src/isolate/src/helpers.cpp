#include "nordend/isolate/helpers.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <poll.h>
#include <span>
#include <string>
#include <string_view>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <system_error>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

#include "nordend/core/i18n.hpp"
#include "nordend/core/log.hpp"
#include "nordend/core/spawn.hpp"
#include "nordend/core/utf8.hpp"
#include "protocol.hpp"

extern char** environ;  // NOLINT(readability-redundant-declaration): POSIX, not in a header

namespace nordend::isolate {
namespace {

picture::Loaded failed(picture::Failure failure, std::string detail) {
    picture::Loaded result;
    result.failure = failure;
    result.detail = std::move(detail);
    return result;
}

std::string errno_text() { return std::error_code{errno, std::generic_category()}.message(); }

// A regular file opened for reading, to be sent to a helper: the helper gets the descriptor,
// never the path. O_NONBLOCK, so that a FIFO named like a photo cannot hang the worker; -1
// (errno set) for anything that is not a regular file.
int open_regular(const std::filesystem::path& path) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOCTTY | O_NONBLOCK);
    if (fd < 0) {
        return -1;
    }
    struct stat info{};
    if (::fstat(fd, &info) != 0 || !S_ISREG(info.st_mode)) {
        ::close(fd);
        errno = EINVAL;
        return -1;
    }
    return fd;
}

// The picture in a helper's memfd, checked against the size it said, and that size against the
// one asked for (0: any): never more pixels than asked for, nor a size that wraps.
std::optional<picture::Image> read_pixels(int fd, std::uint32_t width, std::uint32_t height,
                                          std::uint32_t max_width, std::uint32_t max_height) {
    if (width == 0 || height == 0 || (max_width != 0 && width > max_width) ||
        (max_height != 0 && height > max_height)) {
        return std::nullopt;
    }
    const std::uint64_t pixels = std::uint64_t{width} * height;  // two 32-bit numbers: no wrap
    if (pixels > std::numeric_limits<std::size_t>::max() / 4) {
        return std::nullopt;
    }
    const std::size_t bytes = static_cast<std::size_t>(pixels) * 4;
    struct stat info{};
    if (::fstat(fd, &info) != 0 || std::cmp_not_equal(info.st_size, bytes)) {
        return std::nullopt;
    }
    // Sealed as the helper seals it: the mapping cannot lose pages, nor change while it is read.
    const int seals = ::fcntl(fd, F_GET_SEALS);
    constexpr int wanted = F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE;
    if (seals < 0 || (seals & wanted) != wanted) {
        return std::nullopt;
    }
    void* mapped = ::mmap(nullptr, bytes, PROT_READ, MAP_PRIVATE, fd, 0);
    if (mapped == MAP_FAILED) {
        return std::nullopt;
    }
    picture::Image picture{.width = width, .height = height, .rgba = {}};
    const auto* from = static_cast<const std::uint8_t*>(mapped);
    picture.rgba.assign(from, from + bytes);
    ::munmap(mapped, bytes);
    return picture;
}

// A helper's sealed memfd of exactly size bytes, read whole; nullopt when it is not that. The
// memfd is looked at first: room is made only for what is there.
std::optional<std::vector<std::byte>> read_sealed(int fd, std::size_t size) {
    if (size == 0) {
        return std::vector<std::byte>{};
    }
    struct stat info{};
    if (fd < 0 || ::fstat(fd, &info) != 0 || std::cmp_not_equal(info.st_size, size)) {
        return std::nullopt;
    }
    const int seals = ::fcntl(fd, F_GET_SEALS);
    if (seals < 0 || (seals & F_SEAL_WRITE) == 0 || (seals & F_SEAL_SHRINK) == 0) {
        return std::nullopt;
    }
    std::vector<std::byte> bytes(size);
    std::size_t got = 0;
    while (got < size) {
        const ssize_t read = ::pread(fd, bytes.data() + got, size - got, static_cast<off_t>(got));
        if (read < 0 && errno == EINTR) {
            continue;
        }
        if (read <= 0) {
            return std::nullopt;
        }
        got += static_cast<std::size_t>(read);
    }
    return bytes;
}

}  // namespace

Helpers::Helpers(HelperOptions options)
    : options_{std::move(options)}, reaper_{[this] { close_idle(); }} {
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
    // Sanitizer builds (tests, snapshots) decode several times slower.
    options_.timeout *= 5;
#endif
}

Helpers::~Helpers() {
    {
        const std::scoped_lock lock{mutex_};
        stopping_ = true;
    }
    idle_changed_.notify_all();
    reaper_.join();
    const std::scoped_lock lock{mutex_};
    for (const Helper& helper : idle_) {
        end(helper);
    }
}

void Helpers::close_idle() {
    std::unique_lock lock{mutex_};
    while (!stopping_) {
        if (idle_.empty()) {
            idle_changed_.wait(lock);
            continue;
        }
        const auto oldest = std::ranges::min_element(idle_, {}, &Helper::idle_since);
        const auto deadline = oldest->idle_since + options_.idle;
        if (std::chrono::steady_clock::now() < deadline) {
            idle_changed_.wait_until(lock, deadline);
            continue;
        }
        const Helper expired = *oldest;
        idle_.erase(oldest);
        --count_;
        lock.unlock();
        end(expired);
        freed_.notify_one();
        lock.lock();
    }
}

// Makes sure a helper is gone, with the process it reads a file in, and waits for both: nothing
// left behind, not even a zombie.
int Helpers::end(const Helper& helper) {
    ::close(helper.socket);
    // A helper that has already left keeps its exit status: killing a zombie changes nothing.
    ::kill(helper.pid, SIGKILL);
    int status = 0;
    while (::waitpid(helper.pid, &status, 0) < 0 && errno == EINTR) {
    }
    // The other one is killed with it, but is not Nordend's child. On a share that hangs it may
    // stay: its place among the helpers is then not free.
    pollfd gone{.fd = helper.alive, .events = 0, .revents = 0};
    while (::poll(&gone, 1, -1) < 0 && errno == EINTR) {
    }
    ::close(helper.alive);
    return status;
}

std::size_t Helpers::running() const {
    const std::scoped_lock lock{mutex_};
    return count_;
}

std::optional<Helpers::Helper> Helpers::spawn() const {
    if (options_.program.empty()) {
        return std::nullopt;
    }
    std::array<int, 2> ends{-1, -1};
    if (::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, ends.data()) != 0) {
        return std::nullopt;
    }
    const auto [ours, theirs] = ends;
    std::array<int, 2> alive{-1, -1};
    if (::pipe2(alive.data(), O_CLOEXEC) != 0) {
        ::close(ours);
        ::close(theirs);
        return std::nullopt;
    }
    // Nordend closes idle helpers itself; a helper's own idle time, longer, is only a fallback.
    std::vector<std::string> args{options_.program.string(), "--idle-ms",
                                  std::to_string((options_.idle.count() * 2) + 1000)};
    args.insert(args.end(), options_.args.begin(), options_.args.end());
    std::vector<char*> argv;
    argv.reserve(args.size() + 1);
    for (std::string& arg : args) {
        argv.push_back(arg.data());
    }
    argv.push_back(nullptr);
    const std::array<core::ChildFd, 4> fds{
        {
            // The socket first: with Nordend's stdio closed it may be descriptor 0 or 1.
            {.target = protocol::kSocketFd, .source = theirs},
            {.target = protocol::kAliveFd, .source = alive[1]},
            {.target = STDIN_FILENO},
            {.target = STDOUT_FILENO},
        },
    };
    core::Child child;
    const std::error_code error = core::spawn(
        {.program = argv.front(), .argv = argv.data(), .envp = environ, .fds = fds}, child);
    ::close(theirs);
    ::close(alive[1]);
    if (error) {
        ::close(ours);
        ::close(alive[0]);
        return std::nullopt;
    }
    return Helper{.pid = child.pid, .socket = ours, .alive = alive[0], .idle_since = {}};
}

std::optional<Helpers::Helper> Helpers::take(const std::function<bool()>& stopped) {
    std::unique_lock lock{mutex_};
    while (true) {
        // Idle ones that left meanwhile (their idle time) are let go of here.
        std::erase_if(idle_, [this](const Helper& helper) {
            int status = 0;
            if (::waitpid(helper.pid, &status, WNOHANG) != helper.pid) {
                return false;
            }
            ::close(helper.socket);
            ::close(helper.alive);
            --count_;
            return true;
        });
        if (!idle_.empty()) {
            const Helper helper = idle_.back();
            idle_.pop_back();
            return helper;
        }
        if (count_ < options_.max_helpers) {
            ++count_;
            lock.unlock();
            std::optional<Helper> started = spawn();
            if (!started) {
                lock.lock();
                --count_;
                freed_.notify_one();
            }
            return started;
        }
        if (!stopped) {
            freed_.wait(lock);
            continue;
        }
        // Nothing wakes a request that is no longer wanted, so while it waits it asks every 50 ms,
        // without the lock: stopped is the caller's.
        const bool ready = freed_.wait_for(lock, std::chrono::milliseconds{50}, [&] {
            return !idle_.empty() || count_ < options_.max_helpers;
        });
        lock.unlock();
        if (stopped()) {
            if (ready) {
                freed_.notify_one();
            }
            return std::nullopt;
        }
        lock.lock();
    }
}

void Helpers::give_back(Helper helper) {
    helper.idle_since = std::chrono::steady_clock::now();
    {
        const std::scoped_lock lock{mutex_};
        idle_.push_back(helper);
    }
    freed_.notify_one();
    idle_changed_.notify_one();
}

int Helpers::discard(Helper helper) {
    const int status = end(helper);
    {
        const std::scoped_lock lock{mutex_};
        --count_;
    }
    freed_.notify_one();
    return status;
}

Helpers::Outcome Helpers::exchange(Helper helper, std::span<const std::byte> request,
                                   std::span<const int> fds, protocol::Packet& reply,
                                   std::string& why, std::chrono::milliseconds timeout,
                                   const std::function<bool()>& stopped) {
    if (!protocol::send_packet(helper.socket, request, fds)) {
        return Outcome::again;  // it had already left
    }
    pollfd watched{.fd = helper.socket, .events = POLLIN, .revents = 0};
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    int ready = 0;
    while (true) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now());
        std::int64_t wait = std::max<std::int64_t>(left.count(), 0);
        if (stopped) {
            wait = std::min<std::int64_t>(wait, kStopCheck.count());
        }
        ready = ::poll(&watched, 1, static_cast<int>(wait));
        if (ready < 0 && errno == EINTR) {
            continue;
        }
        if (ready == 0 && stopped && stopped()) {
            why = "stopped";
            return Outcome::failed;  // the helper is let go of, mid-work
        }
        if (ready == 0 && wait < left.count()) {
            continue;  // only a look at stopped
        }
        break;
    }
    if (ready == 0) {
        why = core::trf("the preview helper took longer than {} ms", timeout.count());
        return Outcome::failed;
    }
    std::optional<protocol::Packet> packet = protocol::receive_packet(helper.socket);
    if (!packet) {
        why = core::translatable("the preview helper stopped");
        return Outcome::failed;
    }
    std::uint32_t magic = 0;
    if (packet->length >= sizeof(magic)) {
        std::memcpy(&magic, packet->bytes.data(), sizeof(magic));
    }
    if (magic == protocol::kGoodbyeMagic) {
        packet->close_fds();
        return Outcome::again;  // it was leaving when the request came
    }
    reply = *packet;
    return Outcome::done;
}

bool Helpers::run(std::span<const std::byte> request, std::span<const int> fds,
                  const std::function<bool(protocol::Packet&, std::string&)>& accept,
                  std::string& why, std::optional<std::chrono::milliseconds> timeout, bool end,
                  const std::function<bool()>& stopped) {
    using Clock = std::chrono::steady_clock;
    const auto ms = [](Clock::time_point from, Clock::time_point to) {
        return std::chrono::duration<double, std::milli>(to - from).count();
    };
    why = core::translatable("the preview helper could not start");
    // Twice at most: a helper that had just left gets the request again in a new one.
    for (int attempt = 0; attempt < 2; ++attempt) {
        const Clock::time_point asked = Clock::now();
        const std::optional<Helper> helper = take(stopped);
        const Clock::time_point taken = Clock::now();
        if (!helper) {
            if (stopped && stopped()) {
                why = "stopped";
            } else {
                why = options_.program.empty() ? core::translatable("nordend-preview not found")
                                               : core::trf("the preview helper could not start: {}",
                                                           options_.program.string());
            }
            return false;
        }
        protocol::Packet reply;
        Outcome outcome = exchange(*helper, request, fds, reply, why,
                                   timeout.value_or(options_.timeout), stopped);
        if (outcome == Outcome::done) {
            const Clock::time_point answered = Clock::now();
            const bool accepted = accept(reply, why);
            reply.close_fds();
            log::trace("helper {}: taken in {:.1f} ms, answered in {:.1f} ms, read in {:.1f} ms",
                       helper->pid, ms(asked, taken), ms(taken, answered),
                       ms(answered, Clock::now()));
            if (accepted) {
                if (end) {
                    discard(*helper);
                } else {
                    give_back(*helper);
                }
                return true;
            }
            outcome = Outcome::failed;  // it said something else: not to be trusted again
        }
        const int status = discard(*helper);
        if (WIFEXITED(status) && WEXITSTATUS(status) == protocol::kSandboxFailedExit) {
            why = core::translatable("the preview helper could not set up its sandbox");
            return false;
        }
        if (outcome == Outcome::failed) {
            return false;
        }
    }
    return false;
}

picture::Loaded Helpers::load(const picture::LoadRequest& request) {
    if (request.stopped && request.stopped()) {
        return failed(picture::Failure::unavailable, "stopped");  // not worth a helper
    }
    const int file = open_regular(request.path);
    if (file < 0) {
        return failed(picture::Failure::unreadable, errno_text());
    }

    // A large file waits for its turn before it takes a helper: only so many decode at once. The
    // turn is given back however the request ends.
    struct Turn {
        Helpers* helpers;

        explicit Turn(Helpers* taken) : helpers{taken} {}

        Turn(const Turn&) = delete;
        Turn& operator=(const Turn&) = delete;
        Turn(Turn&&) = delete;
        Turn& operator=(Turn&&) = delete;

        ~Turn() {
            if (helpers != nullptr) {
                {
                    const std::scoped_lock lock{helpers->mutex_};
                    --helpers->large_;
                }
                helpers->large_done_.notify_one();
            }
        }
    };
    struct stat info{};
    const bool large = !request.jumps_queue && ::fstat(file, &info) == 0 &&
                       std::cmp_greater_equal(info.st_size, options_.large_file);
    if (large) {
        const std::size_t at_once = std::max<std::size_t>(options_.large_at_once, 1);
        std::unique_lock lock{mutex_};
        // Nothing wakes a request that is no longer wanted, so while it waits it asks every 50 ms,
        // without the lock: stopped is the caller's.
        while (!large_done_.wait_for(lock, std::chrono::milliseconds{50},
                                     [&] { return large_ < at_once; })) {
            lock.unlock();
            if (request.stopped && request.stopped()) {
                ::close(file);
                return failed(picture::Failure::unavailable, "stopped");
            }
            lock.lock();
        }
        ++large_;
    }
    const Turn turn{large ? this : nullptr};
    const protocol::Request message{
        .magic = protocol::kRequestMagic,
        .kind = request.font ? protocol::Kind::font : protocol::Kind::picture,
        .max_width = request.max_width,
        .max_height = request.max_height,
        .flags = request.jumps_queue ? protocol::kFlagJumpsQueue : 0U};
    picture::Loaded result;
    const auto accept = [&](protocol::Packet& reply, std::string& why) {
        protocol::Response response;
        std::uint32_t magic = 0;
        std::memcpy(&magic, reply.bytes.data(), sizeof(magic));
        if (magic != protocol::kResponseMagic || reply.length < sizeof(response)) {
            why = core::translatable("the preview helper said something else");
            return false;
        }
        std::memcpy(&response, reply.bytes.data(), sizeof(response));
        if (reply.length != sizeof(response) + response.detail_length ||
            response.failure > static_cast<std::uint8_t>(picture::Failure::no_av1_decoder)) {
            why = core::translatable("the preview helper said something else");
            return false;
        }
        constexpr std::uint32_t max_original_side = 65535U * 4U;
        const auto valid_dims = [](std::uint32_t w, std::uint32_t h) {
            return w >= 1 && w <= max_original_side && h >= 1 && h <= max_original_side;
        };
        result.failure = static_cast<picture::Failure>(response.failure);
        result.from_preview = response.from_preview != 0;
        if (valid_dims(response.full_width, response.full_height)) {
            result.full_width = response.full_width;
            result.full_height = response.full_height;
        }
        if (valid_dims(response.shown_width, response.shown_height)) {
            result.shown_width = response.shown_width;
            result.shown_height = response.shown_height;
        }
        result.detail.assign(reinterpret_cast<const char*>(  // NOLINT: bytes to chars
                                 reply.bytes.data() + sizeof(response)),
                             response.detail_length);
        if (result.failure == picture::Failure::none) {
            if (request.font && core::valid_utf8(result.detail)) {
                for (std::size_t at = 0; at < result.detail.size();) {
                    const auto c = core::next_utf8_codepoint(result.detail, at);
                    if (c < 32 || (c >= 127 && c <= 159) || (c >= 0x2028 && c <= 0x202e) ||
                        (c >= 0x2066 && c <= 0x2069)) {
                        result.detail.clear();
                        break;
                    }
                }
                result.specimen_caption = std::move(result.detail);
            }
            std::optional<picture::Image> pixels =
                reply.fds[0] >= 0 ? read_pixels(reply.fds[0], response.width, response.height,
                                                request.max_width, request.max_height)
                                  : std::nullopt;
            if (!pixels) {
                why = core::translatable("the preview helper's pixels are wrong");
                return false;
            }
            result.image = std::move(*pixels);
        }
        return true;
    };
    std::string why;
    const std::array<int, 1> fds{file};
    const bool done = run(std::as_bytes(std::span{&message, 1}), fds, accept, why, std::nullopt,
                          false, request.stopped);
    ::close(file);
    return done ? result : failed(picture::Failure::unavailable, std::move(why));
}

picture::PhotoInfo Helpers::photo_info(const std::filesystem::path& path) {
    const int file = open_regular(path);
    if (file < 0) {
        return {};
    }
    const protocol::Request message{.magic = protocol::kRequestMagic,
                                    .kind = protocol::Kind::photo_info,
                                    .max_width = 0,
                                    .max_height = 0};
    picture::PhotoInfo info;
    const auto accept = [&](protocol::Packet& reply, std::string& why) {
        std::optional<picture::PhotoInfo> decoded =
            protocol::decode_info(std::span{reply.bytes}.first(reply.length));
        if (!decoded) {
            why = core::translatable("the preview helper said something else");
            return false;
        }
        info = std::move(*decoded);
        return true;
    };
    std::string why;
    const std::array<int, 1> fds{file};
    const bool done = run(std::as_bytes(std::span{&message, 1}), fds, accept, why);
    ::close(file);
    return done ? info : picture::PhotoInfo{};
}

text::PdfInfo Helpers::pdf_info(const std::filesystem::path& path) {
    const int file = open_regular(path);
    if (file < 0) {
        text::PdfInfo info;
        info.problem = core::translatable("the file could not be read");
        return info;
    }
    const protocol::Request message{.magic = protocol::kRequestMagic,
                                    .kind = protocol::Kind::pdf_info};
    text::PdfInfo info;
    const auto accept = [&](protocol::Packet& reply, std::string& why) {
        const std::optional<text::PdfInfo> decoded =
            protocol::decode_pdf_info(std::span{reply.bytes}.first(reply.length));
        if (!decoded) {
            why = core::translatable("the preview helper said something else");
            return false;
        }
        info = *decoded;
        return true;
    };
    std::string why;
    const std::array<int, 1> fds{file};
    const bool done = run(std::as_bytes(std::span{&message, 1}), fds, accept, why);
    ::close(file);
    if (!done) {
        text::PdfInfo failed_info;
        failed_info.problem = std::move(why);
        return failed_info;
    }
    return info;
}

text::Loaded Helpers::load_text(const text::LoadRequest& request) {
    const int file = open_regular(request.path);
    if (file < 0) {
        return {.failure = text::Failure::unreadable, .detail = errno_text(), .text = {}};
    }
    const std::vector<std::byte> message = protocol::encode_text_request(
        request.limits, request.path.filename().string(), request.mime);
    text::Loaded result;
    const auto accept = [&](protocol::Packet& reply, std::string& why) {
        protocol::TextResponse response;
        if (reply.length < sizeof(response)) {
            why = core::translatable("the preview helper said something else");
            return false;
        }
        std::memcpy(&response, reply.bytes.data(), sizeof(response));
        if (response.magic != protocol::kTextMagic ||
            reply.length != sizeof(response) + response.detail_length + response.language_length ||
            response.failure > static_cast<std::uint8_t>(text::Failure::unreadable) ||
            response.encoding > static_cast<std::uint8_t>(text::Encoding::cp1252) ||
            response.truncated > 1 || response.crlf > 1 || response.tail > 1 ||
            response.extracted > 1 ||
            ((response.lines > 0 || response.headings > 0 || response.markdown_bytes > 0) &&
             response.failure != 0) ||
            (response.headings > 0 && response.extracted == 0) ||
            response.markdown_bytes > text::kMaxMarkdownPayloadBytes ||
            (response.markdown_bytes > 0 && !request.limits.markdown)) {
            why = core::translatable("the preview helper said something else");
            return false;
        }
        const auto* chars =
            reinterpret_cast<const char*>(reply.bytes.data() + sizeof(response));  // NOLINT
        result.failure = static_cast<text::Failure>(response.failure);
        result.detail.assign(chars, response.detail_length);
        result.text.language.assign(chars + response.detail_length, response.language_length);
        result.text.encoding = static_cast<text::Encoding>(response.encoding);
        result.text.truncated = response.truncated != 0;
        result.text.crlf = response.crlf != 0;
        result.text.tail = response.tail != 0;
        result.text.extracted = response.extracted != 0;
        if (result.failure == text::Failure::none) {
            // A line is at least its '\n' in the file.
            const std::uint64_t most_lines = std::min<std::uint64_t>(
                request.limits.max_lines == 0 ? request.limits.max_bytes : request.limits.max_lines,
                request.limits.max_bytes);
            // Its sizes checked before any room is made for them. Not against max_bytes: tabs
            // made spaces and other encodings made UTF-8 can take more bytes than the file.
            const bool fits =
                response.lines <= most_lines &&
                protocol::text_payload_fits(response.lines, response.bytes, response.spans,
                                            response.headings, request.limits);
            const std::size_t text_size =
                fits
                    ? protocol::text_payload_size(response.bytes, response.spans, response.headings)
                    : 0;
            const std::optional<std::vector<std::byte>> payload =
                fits ? read_sealed(reply.fds[0], text_size + response.markdown_bytes)
                     : std::nullopt;
            if (!payload || !protocol::decode_text_payload(
                                std::span{*payload}.first(text_size), response.lines,
                                response.bytes, response.spans, response.headings,
                                !result.text.language.empty(), request.limits, result.text)) {
                why = core::translatable("the preview helper's text is wrong");
                return false;
            }
            if (response.markdown_bytes > 0) {
                result.text.markdown =
                    protocol::decode_markdown_payload(std::span{*payload}.subspan(text_size));
                if (!result.text.markdown) {
                    why = core::translatable("the preview helper's text is wrong");
                    return false;
                }
            }
        }
        return true;
    };
    std::string why;
    const std::array<int, 1> fds{file};
    const bool done = run(message, fds, accept, why);
    ::close(file);
    if (!done) {
        return {.failure = text::Failure::unavailable, .detail = std::move(why), .text = {}};
    }
    return result;  // moved: a conditional expression here would copy every line
}

namespace {

constexpr std::uint64_t kArchiveBytesPerMs = 40'000;
constexpr std::uint64_t kArchiveMostMs = std::uint64_t{3600} * 1000;
constexpr std::uint64_t kDeflateMostRatio = 1032;  // deflate never inflates more than this

// The time an archive's work may take: the usual one, and a second for every 40 MB read (the
// archive, and more_bytes written), an hour at most. A gzip file (its first two bytes) is read
// as all it may inflate to: a tar.gz of zeros lists 1000 times its size.
std::chrono::milliseconds archive_timeout(std::chrono::milliseconds usual, int file,
                                          std::uint64_t more_bytes) {
    struct stat info{};
    std::uint64_t size = ::fstat(file, &info) == 0 && info.st_size > 0
                             ? static_cast<std::uint64_t>(info.st_size)
                             : 0;
    std::array<unsigned char, 2> magic{};
    if (::pread(file, magic.data(), magic.size(), 0) == 2 && magic[0] == 0x1F && magic[1] == 0x8B) {
        size = size > UINT64_MAX / kDeflateMostRatio ? UINT64_MAX : size * kDeflateMostRatio;
    }
    const std::uint64_t bytes = more_bytes > UINT64_MAX - size ? UINT64_MAX : size + more_bytes;
    return usual + std::chrono::milliseconds{static_cast<std::int64_t>(
                       std::min(bytes / kArchiveBytesPerMs, kArchiveMostMs))};
}

archive::Listing listing_failure(archive::Failure failure, std::string detail) {
    return {.format = archive::Format::unknown,
            .failure = failure,
            .detail = std::move(detail),
            .entries = {}};
}

}  // namespace

archive::Listing Helpers::list_archive(const std::filesystem::path& path,
                                       const archive::Limits& limits,
                                       const archive::Stopped& stopped) {
    if (stopped && stopped()) {
        return listing_failure(archive::Failure::unreadable, "stopped");  // not worth a helper
    }
    const int file = open_regular(path);
    if (file < 0) {
        return listing_failure(archive::Failure::unreadable, errno_text());
    }
    const protocol::ArchiveListRequest message{.magic = protocol::kRequestMagic,
                                               .kind = protocol::Kind::archive_list,
                                               .max_entries = limits.max_entries,
                                               .max_path_bytes = limits.max_path_bytes};
    archive::Listing result;
    const auto accept = [&](protocol::Packet& reply, std::string& why) {
        protocol::ArchiveListResponse response;
        if (reply.length < sizeof(response)) {
            why = core::translatable("the preview helper said something else");
            return false;
        }
        std::memcpy(&response, reply.bytes.data(), sizeof(response));
        if (response.magic != protocol::kArchiveListMagic ||
            reply.length != sizeof(response) + response.detail_length ||
            response.failure > static_cast<std::uint8_t>(archive::Failure::unreadable) ||
            response.format > static_cast<std::uint8_t>(archive::Format::gzip) ||
            response.payload_bytes > protocol::kMaxArchivePayload ||
            (response.entries > 0) != (reply.fds[0] >= 0)) {
            why = core::translatable("the preview helper said something else");
            return false;
        }
        result.failure = static_cast<archive::Failure>(response.failure);
        result.format = static_cast<archive::Format>(response.format);
        result.detail.assign(reinterpret_cast<const char*>(  // NOLINT: bytes to chars
                                 reply.bytes.data() + sizeof(response)),
                             response.detail_length);
        if (response.entries > 0) {
            const std::optional<std::vector<std::byte>> payload =
                read_sealed(reply.fds[0], response.payload_bytes);
            std::optional<std::vector<archive::Entry>> entries =
                payload ? protocol::decode_archive_payload(*payload, response.entries, limits)
                        : std::nullopt;
            if (!entries) {
                why = core::translatable("the preview helper's list is wrong");
                return false;
            }
            result.entries = std::move(*entries);
        }
        return true;
    };
    std::string why;
    const std::array<int, 1> fds{file};
    const bool done = run(std::as_bytes(std::span{&message, 1}), fds, accept, why,
                          archive_timeout(options_.timeout, file, 0), false, stopped);
    ::close(file);
    if (!done) {
        return listing_failure(archive::Failure::unreadable, std::move(why));
    }
    return result;
}

namespace {

// A helper's answer to a read of at most max_bytes, into result; false when it is not one.
bool accept_read(const protocol::Packet& reply, std::uint64_t max_bytes, archive::Read& result,
                 std::string& why) {
    protocol::ArchiveReadResponse response;
    if (reply.length < sizeof(response)) {
        why = core::translatable("the preview helper said something else");
        return false;
    }
    std::memcpy(&response, reply.bytes.data(), sizeof(response));
    if (response.magic != protocol::kArchiveReadMagic ||
        reply.length != sizeof(response) + response.detail_length ||
        response.failure > static_cast<std::uint8_t>(archive::Failure::unreadable) ||
        response.bytes > max_bytes) {
        why = core::translatable("the preview helper said something else");
        return false;
    }
    result.failure = static_cast<archive::Failure>(response.failure);
    result.bytes = response.bytes;
    result.detail.assign(reinterpret_cast<const char*>(  // NOLINT: bytes to chars
                             reply.bytes.data() + sizeof(response)),
                         response.detail_length);
    return true;
}

}  // namespace

class Helpers::Sequence final : public archive::EntrySequence {
public:
    Sequence(std::shared_ptr<Helpers> helpers, const std::filesystem::path& path,
             archive::Format format, std::function<bool()> stopped)
        : helpers_{std::move(helpers)},
          stopped_{std::move(stopped)},
          format_{format},
          file_{open_regular(path)},
          error_{file_ < 0 ? errno_text() : std::string{}} {}

    Sequence(const Sequence&) = delete;
    Sequence& operator=(const Sequence&) = delete;
    Sequence(Sequence&&) = delete;
    Sequence& operator=(Sequence&&) = delete;

    ~Sequence() override {
        // Ended, not given back: it was handed every file's descriptor to write to, and a copy it
        // kept would let it write to them later. The files are looked at once it is gone.
        if (helper_) {
            helpers_->discard(*helper_);
        }
        if (file_ >= 0) {
            ::close(file_);
        }
    }

    archive::Read read(const archive::Entry& entry, int out, std::uint64_t max_bytes) override {
        if (file_ < 0) {
            return {.failure = archive::Failure::unreadable, .detail = error_, .bytes = 0};
        }
        const protocol::ArchiveReadRequest message =
            protocol::encode_archive_read(format_, entry, max_bytes);
        const std::array<int, 2> fds{file_, out};
        const std::chrono::milliseconds timeout =
            archive_timeout(helpers_->options_.timeout, file_, std::min(entry.size, max_bytes));
        std::string why = core::translatable("the preview helper could not start");
        // Twice at most: a helper that had just left gets the request again in a new one.
        for (int attempt = 0; attempt < 2; ++attempt) {
            if (!helper_) {
                helper_ = helpers_->take(stopped_);
                if (!helper_) {
                    if (stopped_ && stopped_()) {
                        why = "stopped";
                    }
                    break;
                }
            }
            protocol::Packet reply;
            Outcome outcome = exchange(*helper_, std::as_bytes(std::span{&message, 1}), fds, reply,
                                       why, timeout, stopped_);
            if (outcome == Outcome::done) {
                archive::Read result;
                const bool accepted = accept_read(reply, max_bytes, result, why);
                reply.close_fds();
                if (accepted) {
                    return result;
                }
                outcome = Outcome::failed;
            }
            helpers_->discard(*helper_);
            helper_.reset();
            if (outcome == Outcome::failed) {
                break;
            }
        }
        return {.failure = archive::Failure::unreadable, .detail = std::move(why), .bytes = 0};
    }

private:
    std::shared_ptr<Helpers> helpers_;
    std::function<bool()> stopped_;
    archive::Format format_;
    int file_;
    std::string error_;
    std::optional<Helper> helper_;  // taken at the first read, ended with the sequence
};

std::unique_ptr<archive::EntrySequence> Helpers::open_sequence(std::shared_ptr<Helpers> helpers,
                                                               const std::filesystem::path& path,
                                                               archive::Format format,
                                                               std::function<bool()> stopped) {
    return std::make_unique<Sequence>(std::move(helpers), path, format, std::move(stopped));
}

archive::Read Helpers::read_archive_entry(const std::filesystem::path& path, archive::Format format,
                                          const archive::Entry& entry, int out,
                                          std::uint64_t max_bytes) {
    const int file = open_regular(path);
    if (file < 0) {
        return {.failure = archive::Failure::unreadable, .detail = errno_text(), .bytes = 0};
    }
    const protocol::ArchiveReadRequest message =
        protocol::encode_archive_read(format, entry, max_bytes);
    archive::Read result;
    const auto accept = [&](protocol::Packet& reply, std::string& why) {
        return accept_read(reply, max_bytes, result, why);
    };
    std::string why;
    const std::array<int, 2> fds{file, out};
    // Ended once it has answered, as a sequence's helper is: it was handed out to write to, and a
    // copy of that descriptor kept would let it change the entry after it is checked (#69).
    const bool done =
        run(std::as_bytes(std::span{&message, 1}), fds, accept, why,
            archive_timeout(options_.timeout, file, std::min(entry.size, max_bytes)), true);
    ::close(file);
    if (!done) {
        return {.failure = archive::Failure::unreadable, .detail = std::move(why), .bytes = 0};
    }
    // The entry as it is now that nothing else can write to it, not the count the helper gave.
    // A failure the helper reported is kept as it said it.
    struct stat written{};
    if (result.failure != archive::Failure::none) {
        return result;
    }
    if (::fstat(out, &written) != 0 ||
        (S_ISREG(written.st_mode) && static_cast<std::uint64_t>(written.st_size) != result.bytes)) {
        return {.failure = archive::Failure::unreadable,
                .detail = core::translatable("not the size the archive says"),
                .bytes = 0};
    }
    return result;
}

void use_engines(const engines::Registry& registry, HelperOptions options) {
    // One set of helpers per engine, shared by what it makes.
    std::vector<std::pair<const engines::Engine*, std::shared_ptr<Helpers>>> started;
    const auto helpers_of = [&](const engines::Engine& engine) {
        for (const auto& [which, helpers] : started) {
            if (which == &engine) {
                return helpers;
            }
        }
        HelperOptions own = options;
        own.program = engine.program;
        if (engine.manifest.helpers) {
            const std::size_t half =
                std::max<std::size_t>(std::thread::hardware_concurrency() / 2U, 1U);
            own.max_helpers = std::min({own.max_helpers, *engine.manifest.helpers, half});
        }
        started.emplace_back(&engine, std::make_shared<Helpers>(std::move(own)));
        return started.back().second;
    };
    const auto first_showing = [&](engines::Shows shows) -> const engines::Engine* {
        for (const engines::Engine& engine : registry.engines()) {
            if (std::ranges::any_of(engine.manifest.families, [&](const engines::Family& family) {
                    return family.shows == shows;
                })) {
                return &engine;
            }
        }
        return nullptr;
    };

    if (const engines::Engine* engine = first_showing(engines::Shows::picture)) {
        struct Maker {
            std::shared_ptr<Helpers> helpers;
            bool info;
        };

        // By type; shared, as a loader is copied for every picture.
        const auto makers = std::make_shared<std::map<std::string, Maker, std::less<>>>();
        const auto picture_engines = std::make_shared<std::vector<Maker>>();
        for (const engines::Engine& each : registry.engines()) {
            bool shows_picture = false;
            bool has_info = false;
            for (const engines::Family& family : each.manifest.families) {
                if (family.shows != engines::Shows::picture) {
                    continue;
                }
                shows_picture = true;
                has_info = has_info || family.info;
                const Maker maker{.helpers = helpers_of(each), .info = family.info};
                for (const std::string& type : family.mime) {
                    makers->emplace(type, maker);
                }
            }
            if (shows_picture) {
                picture_engines->push_back({.helpers = helpers_of(each), .info = has_info});
            }
        }
        const Maker first{
            .helpers = helpers_of(*engine),
            .info = std::ranges::any_of(engine->manifest.families, [](const engines::Family& f) {
                return f.shows == engines::Shows::picture && f.info;
            })};
        const auto maker_of = [makers, first](std::string_view mime) {
            const auto found = makers->find(mime);
            return found != makers->end() ? found->second : first;
        };
        const auto other_of = [picture_engines](const Helpers* tried,
                                                bool need_info) -> std::shared_ptr<Helpers> {
            for (const Maker& candidate : *picture_engines) {
                if (candidate.helpers.get() != tried && (!need_info || candidate.info)) {
                    return candidate.helpers;
                }
            }
            return nullptr;
        };
        picture::set_loader([maker_of, other_of](const picture::LoadRequest& request) {
            const Maker chosen = maker_of(request.mime);
            picture::Loaded loaded = chosen.helpers->load(request);
            if (loaded.failure != picture::Failure::unknown_format || request.font) {
                return loaded;
            }
            const std::shared_ptr<Helpers> other = other_of(chosen.helpers.get(), false);
            if (!other) {
                return loaded;
            }
            if (request.stopped && request.stopped()) {
                return failed(picture::Failure::unavailable, "stopped");
            }
            // A file named with another image format's extension: ask one other engine.
            picture::Loaded retry = other->load(request);
            return retry.failure != picture::Failure::unknown_format ? retry : loaded;
        });
        picture::set_info_loader(
            [maker_of, other_of](const std::filesystem::path& path, std::string_view mime) {
                const Maker chosen = maker_of(mime);
                if (!chosen.info) {
                    return picture::PhotoInfo{};
                }
                picture::PhotoInfo info = chosen.helpers->photo_info(path);
                if (info != picture::PhotoInfo{}) {
                    return info;
                }
                if (const std::shared_ptr<Helpers> other = other_of(chosen.helpers.get(), true)) {
                    return other->photo_info(path);
                }
                return info;
            });
    } else {
        log::warn("no engine makes pictures: no previews of pictures");
    }
    if (const engines::Engine* engine = first_showing(engines::Shows::text)) {
        std::shared_ptr<Helpers> helpers = helpers_of(*engine);
        text::set_loader(
            [helpers](const text::LoadRequest& request) { return helpers->load_text(request); });
    } else {
        log::warn("no engine reads text: no previews of text");
    }
    if (const engines::Engine* engine = first_showing(engines::Shows::pdf)) {
        std::shared_ptr<Helpers> helpers = helpers_of(*engine);
        text::set_pdf_loader(
            [helpers](const std::filesystem::path& path) { return helpers->pdf_info(path); });
    } else {
        log::warn("no engine reads PDF metadata");
    }
    if (const engines::Engine* engine = first_showing(engines::Shows::archive)) {
        std::shared_ptr<Helpers> helpers = helpers_of(*engine);
        archive::set_lister([helpers](const std::filesystem::path& path,
                                      const archive::Limits& limits,
                                      const archive::Stopped& stopped) {
            return helpers->list_archive(path, limits, stopped);
        });
        archive::set_entry_reader([helpers](const std::filesystem::path& path,
                                            archive::Format format, const archive::Entry& entry,
                                            int out, std::uint64_t max_bytes) {
            return helpers->read_archive_entry(path, format, entry, out, max_bytes);
        });
        archive::set_sequence_opener([helpers](const std::filesystem::path& path,
                                               archive::Format format,
                                               std::function<bool()> stopped) {
            return Helpers::open_sequence(helpers, path, format, std::move(stopped));
        });
    } else {
        log::warn("no engine reads archives: archives are not opened");
    }
}

}  // namespace nordend::isolate
