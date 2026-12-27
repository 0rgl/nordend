#include "nordend/fs/compress.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <climits>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <filesystem>
#include <format>
#include <functional>
#include <map>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <system_error>
#include <tuple>
#include <unistd.h>
#include <utility>
#include <vector>
#include <zlib.h>

#include "dir_pins.hpp"
#include "names.hpp"
#include "nordend/core/file.hpp"
#include "nordend/core/i18n.hpp"
#include "nordend/core/utf8.hpp"
#include "nordend/fs/measure.hpp"
#include "nordend/fs/operations.hpp"
#include "nordend/fs/places.hpp"

namespace nordend::fs {
namespace {

constexpr std::size_t kPiece = std::size_t{128} * 1024;  // read from a file at a time
constexpr off_t kWriteback = off_t{8} << 20U;            // written out at a time
constexpr std::size_t kBuffer = std::size_t{1} << 20;    // written to the archive at a time
constexpr int kLevel = 6;                                // zlib's default: size and speed
constexpr std::uint32_t kMax32 = 0xFFFFFFFF;
constexpr std::uint64_t kZip64Above = 0xFFFF0000;  // a file this large may deflate past 4 GiB
constexpr std::string_view kTemporary = ".nordend-part-";

std::string errno_text(int error) {
    return std::error_code{error, std::generic_category()}.message();
}

// Something that stops the archive: its words.
struct Stop {
    std::string why;
};

// What goes in: its path in the archive ('/' between parts), and what it is on disk.
struct Item {
    std::string name;  // "Trip/day 1/a.jpg", also its path below the request's source
    struct stat info{};
    std::string link;  // a symbolic link's target
};

// "Trip/day 1/a.jpg" -> {"Trip/day 1", "a.jpg"}.
std::pair<std::string, std::string> split(const std::string& path) {
    const std::size_t slash = path.rfind('/');
    return slash == std::string::npos ? std::pair{std::string{}, path}
                                      : std::pair{path.substr(0, slash), path.substr(slash + 1)};
}

// The archive's bytes, through a buffer, counted.
class Out {
public:
    explicit Out(int fd) : fd_{fd} { buffer_.reserve(kBuffer); }

    void put(std::span<const std::uint8_t> bytes) {
        offset_ += bytes.size();
        while (!bytes.empty()) {
            const std::size_t room = kBuffer - buffer_.size();
            const std::size_t take = std::min(room, bytes.size());
            buffer_.insert(buffer_.end(), bytes.begin(),
                           bytes.begin() + static_cast<std::ptrdiff_t>(take));
            bytes = bytes.subspan(take);
            if (buffer_.size() == kBuffer) {
                flush();
            }
        }
    }

    void put(std::string_view text) {
        put(std::span{reinterpret_cast<const std::uint8_t*>(text.data()),  // NOLINT: bytes
                      text.size()});
    }

    void le16(std::uint32_t value) {
        const std::array<std::uint8_t, 2> bytes{static_cast<std::uint8_t>(value & 0xFFU),
                                                static_cast<std::uint8_t>((value >> 8U) & 0xFFU)};
        put(bytes);
    }

    void le32(std::uint32_t value) {
        le16(value & 0xFFFFU);
        le16(value >> 16U);
    }

    void le64(std::uint64_t value) {
        le32(static_cast<std::uint32_t>(value & kMax32));
        le32(static_cast<std::uint32_t>(value >> 32U));
    }

    void flush() {
        std::size_t done = 0;
        while (done < buffer_.size()) {
            const ssize_t wrote = ::write(fd_, buffer_.data() + done, buffer_.size() - done);
            if (wrote < 0 && errno == EINTR) {
                continue;
            }
            if (wrote <= 0) {
                throw Stop{core::trf("the archive could not be written: {}",
                                     errno_text(wrote < 0 ? errno : ENOSPC))};
            }
            done += static_cast<std::size_t>(wrote);
        }
        written_ += static_cast<off_t>(done);
        buffer_.clear();
        if (written_ - started_ >= kWriteback) {
            // The disk keeps up with the archive: a cancel does not wait for it at the end.
            write_out(
                waited_, started_,
                SYNC_FILE_RANGE_WAIT_BEFORE | SYNC_FILE_RANGE_WRITE | SYNC_FILE_RANGE_WAIT_AFTER);
            write_out(started_, written_, SYNC_FILE_RANGE_WRITE);
            waited_ = std::exchange(started_, written_);
        }
    }

    [[nodiscard]] std::uint64_t offset() const { return offset_; }

private:
    void write_out(off_t begin, off_t end, unsigned flags) const {
        if (end > begin && ::sync_file_range(fd_, begin, end - begin, flags) != 0 &&
            errno != EINVAL && errno != ESPIPE && errno != ENOSYS && errno != EOPNOTSUPP) {
            throw Stop{core::trf("the archive could not be written: {}", errno_text(errno))};
        }
    }

    int fd_;
    std::vector<std::uint8_t> buffer_;
    std::uint64_t offset_{0};
    off_t written_{0};
    off_t started_{0};  // writeback started up to here
    off_t waited_{0};   // on the disk up to here
};

// Bytes deflated into out: raw (zip) or gzip-wrapped (tar.gz).
class Deflater {
public:
    Deflater(Out& out, bool gzip) : out_{out}, chunk_(kPiece) {
        if (deflateInit2(&z_, kLevel, Z_DEFLATED, gzip ? MAX_WBITS + 16 : -MAX_WBITS, 8,
                         Z_DEFAULT_STRATEGY) != Z_OK) {
            throw Stop{core::tr("out of memory")};
        }
    }

    ~Deflater() { deflateEnd(&z_); }

    Deflater(const Deflater&) = delete;
    Deflater& operator=(const Deflater&) = delete;
    Deflater(Deflater&&) = delete;
    Deflater& operator=(Deflater&&) = delete;

    void put(std::span<const std::uint8_t> bytes) { run(bytes, Z_NO_FLUSH); }

    void put(std::string_view text) {
        put(std::span{reinterpret_cast<const std::uint8_t*>(text.data()),  // NOLINT: bytes
                      text.size()});
    }

    // The end of the stream; the deflater starts again for the next (zip: one per entry).
    void finish() {
        run({}, Z_FINISH);
        deflateReset(&z_);
    }

    // Bytes given out since the last reset.
    [[nodiscard]] std::uint64_t written() const { return written_; }

    void reset_count() { written_ = 0; }

private:
    void run(std::span<const std::uint8_t> bytes, int flush) {
        z_.next_in = const_cast<Bytef*>(bytes.data());  // NOLINT: zlib's API, not changed
        z_.avail_in = static_cast<uInt>(bytes.size());
        for (;;) {
            z_.next_out = chunk_.data();
            z_.avail_out = static_cast<uInt>(chunk_.size());
            const int result = deflate(&z_, flush);
            if (result == Z_STREAM_ERROR) {
                throw Stop{core::tr("compressing failed")};
            }
            const std::size_t made = chunk_.size() - z_.avail_out;
            out_.put(std::span{chunk_}.first(made));
            written_ += made;
            if (flush == Z_FINISH ? result == Z_STREAM_END : z_.avail_out != 0) {
                return;
            }
        }
    }

    Out& out_;
    z_stream z_{};
    std::vector<std::uint8_t> chunk_;
    std::uint64_t written_{0};
};

// Reads a regular file's bytes, piece by piece, checked against what the walk saw.
class Reader {
public:
    // folder: the one the file is in, open.
    Reader(const Item& item, int folder, const core::CancelToken& token,
           const TransferCallbacks& callbacks)
        : item_{item},
          token_{token},
          callbacks_{callbacks},
          fd_{::openat(folder, split(item.name).second.c_str(),
                       O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK)} {
        struct stat now{};
        if (fd_ < 0 || ::fstat(fd_, &now) != 0 || !S_ISREG(now.st_mode) ||
            now.st_dev != item.info.st_dev || now.st_ino != item.info.st_ino) {
            if (fd_ < 0 && errno != ELOOP) {
                throw Stop{std::format("{}: {}", item.name, errno_text(errno))};
            }
            throw Stop{core::trf("{}: changed while being compressed", item.name)};
        }
    }

    ~Reader() {
        if (fd_ >= 0) {
            ::close(fd_);
        }
    }

    Reader(const Reader&) = delete;
    Reader& operator=(const Reader&) = delete;
    Reader(Reader&&) = delete;
    Reader& operator=(Reader&&) = delete;

    // Each piece to use, then: exactly the size the walk saw, or Stop.
    template <typename Use>
    void each(std::vector<std::uint8_t>& piece, const Use& use) {
        const auto size = static_cast<std::uint64_t>(item_.info.st_size);
        std::uint64_t done = 0;
        for (;;) {
            if (transfer_stopped(token_, callbacks_)) {
                throw Stop{};
            }
            const ssize_t got = ::read(fd_, piece.data(), piece.size());
            if (got < 0 && errno == EINTR) {
                continue;
            }
            if (got < 0) {
                throw Stop{std::format("{}: {}", item_.name, errno_text(errno))};
            }
            if (got == 0) {
                break;
            }
            done += static_cast<std::uint64_t>(got);
            if (done > size) {
                break;
            }
            use(std::span<const std::uint8_t>{piece.data(), static_cast<std::size_t>(got)});
        }
        if (done != size) {
            throw Stop{core::trf("{}: changed while being compressed", item_.name)};
        }
    }

private:
    const Item& item_;
    const core::CancelToken& token_;
    const TransferCallbacks& callbacks_;
    int fd_;
};

// The MS-DOS date and time zip headers carry (local time, two-second steps; 1980 at the least).
std::pair<std::uint16_t, std::uint16_t> dos_time(std::int64_t seconds) {
    const auto when = static_cast<time_t>(seconds);
    std::tm local{};
    if (::localtime_r(&when, &local) == nullptr || local.tm_year < 80) {
        return {static_cast<std::uint16_t>((1U << 5U) | 1U), 0};  // 1980-01-01 00:00
    }
    const auto date = static_cast<std::uint16_t>(((local.tm_year - 80) << 9) |
                                                 ((local.tm_mon + 1) << 5) | local.tm_mday);
    const auto time = static_cast<std::uint16_t>((local.tm_hour << 11) | (local.tm_min << 5) |
                                                 (local.tm_sec / 2));
    return {date, time};
}

class Compressor {
public:
    Compressor(const TransferRequest& request, const core::CancelToken& token,
               const TransferCallbacks& callbacks)
        : request_{request}, token_{token}, callbacks_{callbacks}, piece_(kPiece) {}

    TransferResult run() {
        if (request_.archive_name.empty() || request_.archive_name.find('/') != std::string::npos) {
            result_.refused = core::tr("No name for the archive");
            return std::move(result_);
        }
        mounts_ = read_proc_file(request_.mount_table);
        has_gvfs_ = mounts_.contains("fuse.gvfsd-fuse");
        if (is_phone_path(mounts_, request_.destination)) {
            result_.refused = phone_read_only_text();
            return std::move(result_);
        }
        std::error_code away;
        const int source = open_below(request_.root, request_.source, away);
        if (source < 0) {
            result_.refused = core::trf("Cannot make a file in {}: {}",
                                        request_.source.filename().string(), away.message());
            return std::move(result_);
        }
        folders_.emplace(source, std::nullopt);  // a disk mounted in a folder goes too

        DirPins pins;
        pins.pin(request_.destination);
        pins.pin(request_.source);
        pins.pin_entries(request_.source, request_.names);
        progress_.preparing = true;
        report();
        Picked picked = by_folder(request_.source, request_.names);
        result_.errors = std::move(picked.errors);
        for (const ItemsIn& items : picked.folders) {
            const std::string prefix = items.folder.empty() ? "" : items.folder + "/";
            for (const std::string& item : items.names) {
                walk(prefix + item);
                if (transfer_stopped(token_, callbacks_)) {
                    result_.cancelled = true;
                    return std::move(result_);
                }
            }
        }
        if (items_.empty()) {
            result_.refused = core::tr("Nothing to put in the archive");
            return std::move(result_);
        }
        progress_.preparing = false;
        if (!make_temporary()) {
            return std::move(result_);
        }
        std::uint64_t written = 0;
        try {
            Out out{fd_};
            if (request_.tar_gz) {
                write_tar_gz(out);
            } else {
                write_zip(out);
            }
            out.flush();
            written = out.offset();
            if (transfer_stopped(token_, callbacks_)) {
                throw Stop{};
            }
        } catch (const Stop& stop) {
            ::close(fd_);
            ::unlink(temporary_.c_str());
            if (stop.why.empty()) {
                result_.cancelled = true;
            } else {
                result_.refused = stop.why;
            }
            return std::move(result_);
        }
        // An archive that was not written whole never takes its name, and one that has it is on
        // the disk: what it holds may be deleted next.
        const int unsynced =
            ::fsync(fd_) == 0 || errno == EINVAL || errno == ENOSYS || errno == EOPNOTSUPP ? 0
                                                                                           : errno;
        if (::close(fd_) != 0 || unsynced != 0) {
            result_.refused = std::format("{}: {}", request_.archive_name,
                                          errno_text(unsynced != 0 ? unsynced : errno));
            ::unlink(temporary_.c_str());
            return std::move(result_);
        }
        if (transfer_stopped(token_, callbacks_)) {
            ::unlink(temporary_.c_str());
            result_.cancelled = true;
            return std::move(result_);
        }
        publish(written);
        return std::move(result_);
    }

private:
    void report() {
        if (callbacks_.progress) {
            callbacks_.progress(progress_);
        }
    }

    void error(const std::string& name, std::string_view why) {
        result_.errors.push_back(std::format("{}: {}", name, why));
    }

    bool on_gvfs(dev_t device) {
        if (!has_gvfs_) {
            return false;
        }
        const auto [it, added] = on_gvfs_.try_emplace(device, false);
        if (added) {
            it->second = mount_type_of(mounts_, device) == "fuse.gvfsd-fuse";
        }
        return it->second;
    }

    // Everything at top, in name order, without following links (a stack, not recursion: a
    // tree may be deeper than the stack would allow).
    void walk(const std::string& top) {
        std::vector<std::string> waiting{top};
        while (!waiting.empty() && !transfer_stopped(token_, callbacks_)) {
            const std::string name = std::move(waiting.back());
            waiting.pop_back();
            const auto [folder, file] = split(name);
            std::error_code failed;
            const int at = folders_->at(folder, failed);
            if (at < 0) {
                error(name, failed.message());
                continue;
            }
            Item item{.name = name, .info = {}, .link = {}};
            if (::fstatat(at, file.c_str(), &item.info, AT_SYMLINK_NOFOLLOW) != 0) {
                error(name, errno_text(errno));
                continue;
            }
            if (S_ISLNK(item.info.st_mode)) {
                std::array<char, PATH_MAX> target{};
                const ssize_t length = ::readlinkat(at, file.c_str(), target.data(), target.size());
                if (length < 0) {
                    error(name, errno_text(errno));
                    continue;
                }
                item.link.assign(target.data(), static_cast<std::size_t>(length));
                items_.push_back(std::move(item));
                continue;
            }
            if (S_ISREG(item.info.st_mode)) {
                if ((item.info.st_mode & (S_IXUSR | S_IXGRP | S_IXOTH)) != 0 &&
                    on_gvfs(item.info.st_dev) && gvfs_invents_execute(at, mounts_)) {
                    item.info.st_mode &= ~static_cast<mode_t>(S_IXUSR | S_IXGRP | S_IXOTH);
                }
                progress_.bytes_total += static_cast<std::uint64_t>(item.info.st_size);
                ++progress_.files_total;
                items_.push_back(std::move(item));
                continue;
            }
            if (!S_ISDIR(item.info.st_mode)) {
                error(name, core::tr("not a file, left out"));
                continue;
            }
            items_.push_back(std::move(item));
            const int inside = folders_->at(name, failed);
            std::vector<std::string> children =
                inside < 0 ? std::vector<std::string>{} : names_at(inside, failed);
            if (failed) {
                error(name, failed.message());
            }
            // Last pushed, first taken: in name order.
            std::ranges::sort(children, std::greater{});
            for (const std::string& child : children) {
                waiting.push_back(std::format("{}/{}", name, child));
            }
        }
    }

    bool make_temporary() {
        std::random_device random;
        for (int attempt = 0; attempt < 16; ++attempt) {
            temporary_ = request_.destination / std::format("{}{:08x}", kTemporary, random());
            fd_ = ::open(temporary_.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW,
                         0644);
            if (fd_ >= 0) {
                return true;
            }
            if (errno != EEXIST) {
                break;
            }
        }
        result_.refused =
            std::format("{}: {}", request_.destination.filename().string(), errno_text(errno));
        return false;
    }

    // A file's bytes through use, counted in the progress.
    template <typename Use>
    void read_file(const Item& item, const Use& use) {
        progress_.current = item.name;
        report();
        std::error_code unopened;
        const int folder = folders_->at(split(item.name).first, unopened);
        if (folder < 0) {
            throw Stop{std::format("{}: {}", item.name, unopened.message())};
        }
        Reader reader{item, folder, token_, callbacks_};
        reader.each(piece_, [&](std::span<const std::uint8_t> bytes) {
            use(bytes);
            progress_.bytes_done += bytes.size();
            report();
        });
        ++progress_.files_done;
        ++result_.files_done;
        result_.bytes_done += static_cast<std::uint64_t>(item.info.st_size);
    }

    // --- zip ---

    struct Central {
        std::string name;
        std::uint16_t flags{0};
        std::uint16_t method{0};
        std::uint16_t date{0};
        std::uint16_t time{0};
        std::uint32_t crc{0};
        std::uint64_t packed{0};
        std::uint64_t size{0};
        std::uint64_t local{0};
        std::uint32_t external{0};
        std::int64_t mtime{0};
        bool zip64{false};
    };

    static void put_unix_time(Out& out, std::int64_t mtime) {
        out.le16(0x5455);  // extended timestamp: the modification time, UTC
        out.le16(5);
        const std::array<std::uint8_t, 1> flags{1};
        out.put(flags);
        out.le32(static_cast<std::uint32_t>(
            static_cast<std::int32_t>(std::clamp<std::int64_t>(mtime, INT32_MIN, INT32_MAX))));
    }

    void write_zip(Out& out) {
        std::vector<Central> centrals;
        centrals.reserve(items_.size());
        Deflater deflater{out, false};
        for (const Item& item : items_) {
            Central central;
            const bool folder = S_ISDIR(item.info.st_mode);
            const bool link = S_ISLNK(item.info.st_mode);
            central.name = folder ? item.name + "/" : item.name;
            central.mtime = item.info.st_mtim.tv_sec;
            std::tie(central.date, central.time) = dos_time(central.mtime);
            central.external =
                (static_cast<std::uint32_t>(item.info.st_mode) << 16U) | (folder ? 0x10U : 0U);
            central.flags = core::valid_utf8(central.name) ? 0x0800 : 0;
            central.local = out.offset();
            const bool file = !folder && !link;
            central.zip64 = file && std::cmp_greater_equal(item.info.st_size, kZip64Above);
            if (!file) {
                // Stored: its bytes (a link's target) known before the header.
                central.method = 0;
                central.size = link ? item.link.size() : 0;
                central.packed = central.size;
                central.crc = static_cast<std::uint32_t>(
                    crc32(0, reinterpret_cast<const Bytef*>(item.link.data()),  // NOLINT: bytes
                          static_cast<uInt>(item.link.size())));
                put_local(out, central);
                out.put(item.link);
                centrals.push_back(std::move(central));
                continue;
            }
            central.method = 8;
            central.flags |= 0x0008;  // sizes and checksum after the data
            put_local(out, central);
            auto crc = static_cast<std::uint32_t>(crc32(0, nullptr, 0));
            deflater.reset_count();
            read_file(item, [&](std::span<const std::uint8_t> bytes) {
                crc = static_cast<std::uint32_t>(
                    crc32(crc, bytes.data(), static_cast<uInt>(bytes.size())));
                deflater.put(bytes);
            });
            deflater.finish();
            central.crc = crc;
            central.size = static_cast<std::uint64_t>(item.info.st_size);
            central.packed = deflater.written();
            if (!central.zip64 && central.packed >= kMax32) {
                throw Stop{core::trf("{}: grew too large while being compressed", item.name)};
            }
            out.le32(0x08074b50);  // the data descriptor
            out.le32(central.crc);
            if (central.zip64) {
                out.le64(central.packed);
                out.le64(central.size);
            } else {
                out.le32(static_cast<std::uint32_t>(central.packed));
                out.le32(static_cast<std::uint32_t>(central.size));
            }
            centrals.push_back(std::move(central));
        }
        const std::uint64_t directory = out.offset();
        for (const Central& central : centrals) {
            put_central(out, central);
        }
        const std::uint64_t directory_size = out.offset() - directory;
        const std::uint64_t count = centrals.size();
        if (count >= 0xFFFF || directory >= kMax32 || directory_size >= kMax32) {
            const std::uint64_t record = out.offset();
            out.le32(0x06064b50);  // ZIP64 end of central directory
            out.le64(44);
            out.le16(0x033F);
            out.le16(45);
            out.le32(0);
            out.le32(0);
            out.le64(count);
            out.le64(count);
            out.le64(directory_size);
            out.le64(directory);
            out.le32(0x07064b50);  // its locator
            out.le32(0);
            out.le64(record);
            out.le32(1);
        }
        out.le32(0x06054b50);
        out.le16(0);
        out.le16(0);
        out.le16(static_cast<std::uint32_t>(std::min<std::uint64_t>(count, 0xFFFF)));
        out.le16(static_cast<std::uint32_t>(std::min<std::uint64_t>(count, 0xFFFF)));
        out.le32(static_cast<std::uint32_t>(std::min<std::uint64_t>(directory_size, kMax32)));
        out.le32(static_cast<std::uint32_t>(std::min<std::uint64_t>(directory, kMax32)));
        out.le16(0);
    }

    static void put_local(Out& out, const Central& central) {
        out.le32(0x04034b50);
        out.le16(central.zip64 ? 45 : 20);
        out.le16(central.flags);
        out.le16(central.method);
        out.le16(central.time);
        out.le16(central.date);
        // Sizes and checksum after the data: zeros here (ZIP64: all ones, the field below).
        const bool later = (central.flags & 0x0008U) != 0;
        std::uint32_t packed = later ? 0 : static_cast<std::uint32_t>(central.packed);
        std::uint32_t size = later ? 0 : static_cast<std::uint32_t>(central.size);
        if (central.zip64) {
            packed = kMax32;
            size = kMax32;
        }
        out.le32(later ? 0 : central.crc);
        out.le32(packed);
        out.le32(size);
        out.le16(static_cast<std::uint32_t>(central.name.size()));
        out.le16(9 + (central.zip64 ? 20 : 0));
        out.put(central.name);
        if (central.zip64) {
            out.le16(0x0001);  // ZIP64: the sizes come in the data descriptor
            out.le16(16);
            out.le64(0);
            out.le64(0);
        }
        put_unix_time(out, central.mtime);
    }

    static void put_central(Out& out, const Central& central) {
        const bool wide_size = central.size >= kMax32 || central.zip64;
        const bool wide_packed = central.packed >= kMax32 || central.zip64;
        const bool wide_local = central.local >= kMax32;
        const std::uint32_t wide =
            (wide_size ? 8U : 0U) + (wide_packed ? 8U : 0U) + (wide_local ? 8U : 0U);
        out.le32(0x02014b50);
        out.le16(0x033F);  // made by Unix, spec 6.3
        out.le16(wide > 0 ? 45 : 20);
        out.le16(central.flags);
        out.le16(central.method);
        out.le16(central.time);
        out.le16(central.date);
        out.le32(central.crc);
        out.le32(wide_packed ? kMax32 : static_cast<std::uint32_t>(central.packed));
        out.le32(wide_size ? kMax32 : static_cast<std::uint32_t>(central.size));
        out.le16(static_cast<std::uint32_t>(central.name.size()));
        out.le16(9 + (wide > 0 ? 4 + wide : 0));
        out.le16(0);  // comment
        out.le16(0);  // disk
        out.le16(0);  // internal attributes
        out.le32(central.external);
        out.le32(wide_local ? kMax32 : static_cast<std::uint32_t>(central.local));
        out.put(central.name);
        if (wide > 0) {
            out.le16(0x0001);
            out.le16(wide);
            if (wide_size) {
                out.le64(central.size);
            }
            if (wide_packed) {
                out.le64(central.packed);
            }
            if (wide_local) {
                out.le64(central.local);
            }
        }
        put_unix_time(out, central.mtime);
    }

    // --- tar.gz (pax) ---

    // A ustar header: what fits; the rest is said in a pax header before it.
    static std::array<char, 512> ustar(std::string_view name, const struct stat& info, char type,
                                       std::uint64_t size, std::string_view link) {
        std::array<char, 512> block{};
        const auto text = [&block](std::size_t at, std::size_t width, std::string_view value) {
            std::ranges::copy(value.substr(0, width),
                              block.begin() + static_cast<std::ptrdiff_t>(at));
        };
        const auto octal = [&block](std::size_t at, std::size_t width, std::uint64_t value) {
            std::string digits(width - 1, '0');
            for (std::size_t i = width - 1; i-- > 0 && value > 0; value >>= 3U) {
                digits[i] = static_cast<char>('0' + (value & 7U));
            }
            std::ranges::copy(digits, block.begin() + static_cast<std::ptrdiff_t>(at));
        };
        text(0, 100, name);
        octal(100, 8, info.st_mode & 07777U);
        octal(108, 8, std::min<std::uint64_t>(info.st_uid, 07777777));
        octal(116, 8, std::min<std::uint64_t>(info.st_gid, 07777777));
        octal(124, 12, std::min<std::uint64_t>(size, 077777777777));
        octal(136, 12,
              static_cast<std::uint64_t>(
                  std::clamp<std::int64_t>(info.st_mtim.tv_sec, 0, 077777777777)));
        block[156] = type;
        text(157, 100, link);
        text(257, 6, std::string_view{"ustar\0", 6});
        text(263, 2, "00");
        std::fill(block.begin() + 148, block.begin() + 156, ' ');
        unsigned sum = 0;
        for (const char c : block) {
            sum += static_cast<unsigned char>(c);
        }
        octal(148, 7, sum);
        return block;
    }

    // "30 path=…\n": the length counts itself.
    static std::string pax_record(std::string_view key, std::string_view value) {
        const std::size_t body = key.size() + value.size() + 3;  // ' ', '=', '\n'
        std::size_t length = body + 1;
        while (std::to_string(length).size() + body != length) {
            ++length;
        }
        return std::format("{} {}={}\n", length, key, value);
    }

    static void pad(Deflater& out, std::uint64_t size) {
        static const std::array<char, 512> kZeros{};
        if (const std::uint64_t rest = size % 512; rest != 0) {
            out.put(std::string_view{kZeros.data(), 512 - rest});
        }
    }

    void write_tar_gz(Out& out) {
        Deflater gzip{out, true};
        for (const Item& item : items_) {
            const bool folder = S_ISDIR(item.info.st_mode);
            const bool link = S_ISLNK(item.info.st_mode);
            const std::string name = folder ? item.name + "/" : item.name;
            const auto size = link || folder ? 0 : static_cast<std::uint64_t>(item.info.st_size);
            std::string pax;
            if (name.size() > 100) {
                pax += pax_record("path", name);
            }
            if (item.link.size() > 100) {
                pax += pax_record("linkpath", item.link);
            }
            if (size > 077777777777) {
                pax += pax_record("size", std::to_string(size));
            }
            if (item.info.st_mtim.tv_sec < 0 || item.info.st_mtim.tv_sec > 077777777777) {
                pax += pax_record("mtime", std::to_string(item.info.st_mtim.tv_sec));
            }
            if (!pax.empty()) {
                const std::array<char, 512> header =
                    ustar("././@PaxHeader", item.info, 'x', pax.size(), {});
                gzip.put(std::string_view{header.data(), header.size()});
                gzip.put(pax);
                pad(gzip, pax.size());
            }
            char type = '0';
            if (folder) {
                type = '5';
            } else if (link) {
                type = '2';
            }
            const std::array<char, 512> header = ustar(name, item.info, type, size, item.link);
            gzip.put(std::string_view{header.data(), header.size()});
            if (!folder && !link) {
                read_file(item, [&](std::span<const std::uint8_t> bytes) { gzip.put(bytes); });
                pad(gzip, size);
            }
        }
        static const std::array<char, 1024> kEnd{};
        gzip.put(std::string_view{kEnd.data(), kEnd.size()});
        gzip.finish();
    }

    // The archive under its name, or the first free "x 2"; never over anything.
    void publish(std::uint64_t written) {
        struct stat dest_info{};
        const bool copies_only = ::stat(request_.destination.c_str(), &dest_info) == 0 &&
                                 takes_copies_only(mount_type_of(mounts_, dest_info.st_dev));
        // "Trip 2.tar.gz", "Trip 2.zip": the number before the whole ending.
        const std::string& wanted = request_.archive_name;
        const std::size_t dot = extension_start(wanted);
        std::string name = wanted;
        std::error_code error;
        for (int attempt = 0; attempt < 1000; ++attempt) {
            if (attempt > 0) {
                name =
                    std::format("{} {}{}", wanted.substr(0, dot), attempt + 1, wanted.substr(dot));
            }
            const std::filesystem::path target = request_.destination / name;
            error = place_new_at(AT_FDCWD, temporary_.c_str(), AT_FDCWD, target.c_str());
            if (!error) {
                if (copies_only) {
                    if (const VerifiedWrite check =
                            verify_written_file(AT_FDCWD, target.c_str(), written);
                        check.error) {
                        result_.refused = std::format("{}: {}", name, check.problem);
                        return;
                    }
                }
                [[maybe_unused]] const std::error_code ignored =
                    core::sync_directory(request_.destination);
                result_.placed.push_back(name);
                result_.items.push_back({.from = {}, .to = target});
                return;
            }
            if (error != std::errc::file_exists) {
                break;
            }
        }
        result_.refused = std::format("{}: {}", request_.archive_name, errno_text(error.value()));
        ::unlink(temporary_.c_str());
    }

    const TransferRequest& request_;
    const core::CancelToken& token_;
    const TransferCallbacks& callbacks_;
    std::optional<OpenFolders> folders_;
    std::vector<Item> items_;
    std::vector<std::uint8_t> piece_;
    TransferProgress progress_;
    TransferResult result_;
    std::string mounts_;
    bool has_gvfs_{false};
    std::map<dev_t, bool> on_gvfs_;
    std::filesystem::path temporary_;
    int fd_{-1};
};

}  // namespace

TransferResult run_compress(const TransferRequest& request, const core::CancelToken& token,
                            const TransferCallbacks& callbacks) {
    if (const std::optional<FstabMount> missing =
            missing_mount(request.fstab, request.destination)) {
        TransferResult result;
        result.refused = unmounted_text(*missing);
        return result;
    }
    return Compressor{request, token, callbacks}.run();
}

std::string archive_name_for(const std::vector<std::string>& names, bool first_is_folder,
                             bool tar_gz) {
    // TRANSLATORS: The start of the name of a new archive: "Archive.zip".
    std::string stem = default_name(core::tr("Archive"), "Archive");
    if (names.size() == 1) {
        stem = names.front();
        if (!first_is_folder) {
            stem.resize(extension_start(stem));
        }
    }
    return stem + (tar_gz ? ".tar.gz" : ".zip");
}

}  // namespace nordend::fs
