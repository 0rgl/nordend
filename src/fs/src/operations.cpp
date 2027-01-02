#include "nordend/fs/operations.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cstdio>
#include <dirent.h>
#include <expected>
#include <fcntl.h>
#include <format>
#include <linux/magic.h>
#include <map>
#include <poll.h>
#include <random>
#include <span>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>

#include "names.hpp"
#include "nordend/core/i18n.hpp"
#include "nordend/fs/measure.hpp"
#include "nordend/fs/places.hpp"
#include "nordend/fs/transfer.hpp"

namespace nordend::fs {
namespace {

std::error_code last_error() { return {errno, std::generic_category()}; }

bool taken(const std::filesystem::path& path) {
    struct stat info{};
    return lstat(path.c_str(), &info) == 0;
}

// rename(2) that fails with EEXIST instead of replacing to.
std::error_code rename_noreplace(const std::filesystem::path& from,
                                 const std::filesystem::path& to) {
    if (renameat2(AT_FDCWD, from.c_str(), AT_FDCWD, to.c_str(), RENAME_NOREPLACE) == 0) {
        return {};
    }
    if (!no_rename_noreplace(errno)) {
        return last_error();
    }
    // A file system without RENAME_NOREPLACE (some network and FUSE ones): check, then rename.
    // Another program could still slip a file in between; there is no better way there.
    if (taken(to)) {
        return std::make_error_code(std::errc::file_exists);
    }
    return std::rename(from.c_str(), to.c_str()) == 0 ? std::error_code{} : last_error();
}

// The folder's names; none, and error set, when it cannot be read to the end.
std::vector<std::string> listing(const std::filesystem::path& directory, std::error_code& error) {
    std::vector<std::string> names;
    const auto started = std::chrono::steady_clock::now();
    for (std::filesystem::directory_iterator it{directory, error}, end; !error && it != end;
         it.increment(error)) {
        names.push_back(it->path().filename().string());
    }
    if (!error) {
        error = cut_listing(started, directory);
    }
    if (error) {
        names.clear();
    }
    return names;
}

// to is from in another case, where case does not count: the same file, and not in the folder's
// listing as spelled. names: that listing, read here when still empty; a folder that cannot be
// listed (it has from at least) tells nothing.
bool case_change(const std::filesystem::path& directory, std::vector<std::string>& names,
                 const std::string& from, const std::string& to) {
    if (!only_case_differs(from, to) ||
        !same_file(AT_FDCWD, (directory / from).c_str(), (directory / to).c_str())) {
        return false;
    }
    std::error_code unread;
    if (names.empty()) {
        names = listing(directory, unread);
    }
    return !unread && std::ranges::find(names, to) == names.end();
}

// rename_noreplace() of directory/from to directory/to, which also changes only the case of a name
// where case does not count (FAT, exFAT, casefold): there to finds from itself, so it goes through
// a hidden name. Should the way back from it fail, stranded says where the entry is.
std::error_code rename_or_recase(const std::filesystem::path& directory,
                                 std::vector<std::string>& names, const std::string& from,
                                 const std::string& to, std::string& stranded) {
    std::error_code error = rename_noreplace(directory / from, directory / to);
    if (error != std::errc::file_exists || !case_change(directory, names, from, to)) {
        return error;
    }
    std::random_device random;
    std::string hidden;
    for (int attempt = 0; attempt < 16 && error == std::errc::file_exists; ++attempt) {
        hidden = hidden_name(random);
        error = rename_noreplace(directory / from, directory / hidden);
    }
    if (error) {
        return error;
    }
    error = rename_noreplace(directory / hidden, directory / to);
    if (error && rename_noreplace(directory / hidden, directory / from)) {
        stranded = core::trf("“{}” could not be named “{}” again", hidden, from);
    }
    return error;
}

// A hidden file written in a directory, until it takes its name: gone unless published.
class Draft {
public:
    Draft() = default;
    Draft(const Draft&) = delete;
    Draft& operator=(const Draft&) = delete;
    Draft(Draft&&) = delete;
    Draft& operator=(Draft&&) = delete;

    ~Draft() {
        if (fd_ >= 0) {
            close(fd_);
        }
        if (!path_.empty()) {
            unlink(path_.c_str());
        }
    }

    [[nodiscard]] bool is_open() const noexcept { return fd_ >= 0; }

    [[nodiscard]] std::error_code open(const std::filesystem::path& directory) {
        std::random_device random;
        for (int attempt = 0; attempt < 16; ++attempt) {
            std::filesystem::path path =
                directory / std::format(".nordend-part-{:08x}", random());  // as a copy's
            fd_ = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0666);
            if (fd_ >= 0) {
                path_ = std::move(path);
                return {};
            }
            if (errno != EEXIST) {
                break;
            }
        }
        return last_error();
    }

    [[nodiscard]] std::error_code write(std::string_view bytes) const {
        while (!bytes.empty()) {
            const ssize_t wrote = ::write(fd_, bytes.data(), bytes.size());
            if (wrote < 0) {
                if (errno == EINTR) {
                    continue;
                }
                return last_error();
            }
            bytes.remove_prefix(static_cast<std::size_t>(wrote));
        }
        return {};
    }

    // Closes it and gives it "stem extension", else "stem 2extension"...: the first free name.
    [[nodiscard]] Saved publish(const std::filesystem::path& directory, std::string_view stem,
                                std::string_view extension) {
        const int fd = std::exchange(fd_, -1);
        if (close(fd) != 0) {
            return {.name = {}, .problem = SaveProblem::failed, .error = last_error()};
        }
        std::error_code error = std::make_error_code(std::errc::file_exists);
        constexpr int tries = 10'000;
        for (int i = 1; i <= tries && error == std::errc::file_exists; ++i) {
            std::string name = i == 1 ? std::format("{}{}", stem, extension)
                                      : std::format("{} {}{}", stem, i, extension);
            error = rename_noreplace(path_, directory / name);
            if (!error) {
                path_.clear();
                return {.name = std::move(name), .problem = SaveProblem::none, .error = {}};
            }
        }
        return {.name = {}, .problem = SaveProblem::failed, .error = error};
    }

private:
    std::filesystem::path path_;
    int fd_{-1};
};

Saved problem(SaveProblem problem, std::error_code error = {}) {
    return {.name = {}, .problem = problem, .error = error};
}

}  // namespace

std::optional<std::string> name_problem(std::string_view name) {
    if (name.empty()) {
        return core::tr("A name cannot be empty");
    }
    if (name == "." || name == "..") {
        return core::tr("A name cannot be . or ..");
    }
    if (name.find('/') != std::string_view::npos) {
        return core::tr("A name cannot contain /");
    }
    if (name.find('\0') != std::string_view::npos) {
        return core::tr("A name cannot contain a NUL character");
    }
    if (name.size() > NAME_MAX) {
        return core::trf("The name is too long ({} bytes at most)", NAME_MAX);
    }
    return std::nullopt;
}

std::size_t extension_start(std::string_view name) noexcept {
    const std::size_t dot = name.rfind('.');
    if (dot == std::string_view::npos || dot == 0) {
        return name.size();
    }
    constexpr std::string_view tar = ".tar";
    constexpr std::array<std::string_view, 11> compressors{
        "gz", "bz2", "xz", "zst", "zstd", "lz", "lz4", "lzma", "lzo", "lrz", "z"};
    const auto same = [](std::string_view a, std::string_view b) {
        return std::ranges::equal(a, b, [](char x, char y) {
            const auto lower = [](char c) {
                return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
            };
            return lower(x) == lower(y);
        });
    };
    if (dot > tar.size() && same(name.substr(dot - tar.size(), tar.size()), tar) &&
        std::ranges::any_of(compressors, [&](std::string_view suffix) {
            return same(name.substr(dot + 1), suffix);
        })) {
        return dot - tar.size();
    }
    return dot;
}

bool may_be_short_name(std::string_view name) noexcept {
    name = name.substr(0, name.find_last_not_of('.') + 1);  // FAT ignores dots at the end
    const std::size_t dot = std::min(name.find('.'), name.size());
    const std::string_view stem = name.substr(0, dot);
    const std::string_view extension = name.substr(std::min(dot + 1, name.size()));
    const std::size_t tilde = stem.rfind('~');
    const auto length = [](std::string_view text) {
        return std::ranges::count_if(
            text, [](char c) { return (static_cast<unsigned char>(c) & 0xC0U) != 0x80U; });
    };
    return tilde != std::string_view::npos && tilde + 1 < stem.size() && length(stem) <= 8 &&
           length(extension) <= 3 && !extension.contains('.') &&
           std::ranges::all_of(stem.substr(tilde + 1), [](char c) {
               return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
           });
}

bool is_other_short_name(const std::filesystem::path& folder, std::string_view name) {
    constexpr std::array<std::uint64_t, 7> with_short_names{
        MSDOS_SUPER_MAGIC, kNtfsMagic,       kNtfs3Magic,     FUSE_SUPER_MAGIC,
        SMB_SUPER_MAGIC,   CIFS_SUPER_MAGIC, SMB2_SUPER_MAGIC};
    struct statfs disk{};
    if (!may_be_short_name(name) || !taken(folder / name) ||
        (statfs(folder.c_str(), &disk) == 0 &&
         !std::ranges::contains(with_short_names, static_cast<std::uint64_t>(disk.f_type)))) {
        return false;
    }
    const std::string wanted = folded(name);
    std::error_code error;  // a folder that cannot be listed: the name may be another's
    for (std::filesystem::directory_iterator it{folder, error}, end; !error && it != end;
         it.increment(error)) {
        const std::string entry = it->path().filename().string();
        if (entry == name || folded(entry) == wanted) {
            return false;
        }
    }
    return true;
}

std::string default_name(std::string_view translated, std::string_view english) {
    return std::string{name_problem(translated) ? english : translated};
}

MadeFolder make_folder(const std::filesystem::path& directory, std::string_view base,
                       const std::filesystem::path& mount_table) {
    if (is_phone_path(read_proc_file(mount_table), directory)) {
        return {.name = {},
                .error = std::make_error_code(std::errc::read_only_file_system),
                .problem = phone_read_only_text()};
    }
    constexpr int tries = 10'000;
    for (int i = 1; i <= tries; ++i) {
        std::string name = i == 1 ? std::string{base} : std::format("{} {}", base, i);
        if (mkdir((directory / name).c_str(), 0777) == 0) {
            return {.name = std::move(name), .error = {}};
        }
        if (errno != EEXIST) {
            return {.name = {}, .error = last_error()};
        }
    }
    return {.name = {}, .error = std::make_error_code(std::errc::file_exists)};
}

MadeFile make_file(const std::filesystem::path& directory, std::string_view name,
                   const std::filesystem::path& from, const std::filesystem::path& mount_table) {
    const std::string mounts = read_proc_file(mount_table);
    if (is_phone_path(mounts, directory)) {
        return {.name = {},
                .error = std::make_error_code(std::errc::read_only_file_system),
                .problem = phone_read_only_text()};
    }
    int source = -1;
    mode_t mode = 0666;  // less the umask, as any new file
    if (!from.empty()) {
        source = open(from.c_str(), O_RDONLY | O_CLOEXEC);
        struct stat info{};
        if (source < 0 || fstat(source, &info) != 0) {
            const std::error_code error = last_error();
            if (source >= 0) {
                close(source);
            }
            return {.name = {}, .error = error};
        }
        mode = info.st_mode & 0777;
    }
    const auto copy_into = [source](int fd, std::uint64_t& written) -> std::error_code {
        std::error_code error;
        std::array<char, 65536> buffer{};
        written = 0;
        for (ssize_t got = 0; source >= 0 && !error;) {
            got = read(source, buffer.data(), buffer.size());
            if (got == 0) {
                break;
            }
            if (got < 0) {
                if (errno != EINTR) {
                    error = last_error();
                }
                continue;
            }
            for (ssize_t done = 0; done < got && !error;) {
                const ssize_t wrote =
                    write(fd, buffer.data() + done, static_cast<std::size_t>(got - done));
                if (wrote < 0 && errno != EINTR) {
                    error = last_error();
                } else if (wrote > 0) {
                    done += wrote;
                    written += static_cast<std::uint64_t>(wrote);
                }
            }
        }
        return error;
    };

    const auto [stem, extension] = split_extension(name);
    MadeFile made{.name = {}, .error = std::make_error_code(std::errc::file_exists)};
    constexpr int tries = 10'000;
    struct stat dir_info{};
    const bool copies_only = stat(directory.c_str(), &dir_info) == 0 &&
                             takes_copies_only(mount_type_of(mounts, dir_info.st_dev));

    if (copies_only) {
        // On gvfs/MTP, write into a hidden temporary, rename into place, and verify the size.
        std::random_device random;
        std::filesystem::path temp;
        int fd = -1;
        for (int attempt = 0; attempt < 16; ++attempt) {
            temp = directory / std::format(".nordend-part-{:08x}", random());
            fd = open(temp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, mode);
            if (fd >= 0 || errno != EEXIST) {
                break;
            }
        }
        if (fd < 0) {
            made.error = last_error();
        } else {
            std::uint64_t written = 0;
            std::error_code error = copy_into(fd, written);
            if (close(fd) != 0 && !error) {
                error = last_error();
            }
            if (error) {
                unlink(temp.c_str());
                made.error = error;
            } else {
                for (int i = 1; i <= tries; ++i) {
                    std::string candidate =
                        i == 1 ? std::string{name} : std::format("{} {}{}", stem, i, extension);
                    const std::filesystem::path path = directory / candidate;
                    error = place_new_at(AT_FDCWD, temp.c_str(), AT_FDCWD, path.c_str());
                    if (error == std::errc::file_exists) {
                        continue;
                    }
                    if (error) {
                        unlink(temp.c_str());
                        made.error = error;
                        break;
                    }
                    const VerifiedWrite check =
                        verify_written_file(AT_FDCWD, path.c_str(), written);
                    if (check.error) {
                        made.error = check.error;
                        made.problem = std::format("{}: {}", candidate, check.problem);
                    } else {
                        made = {.name = std::move(candidate), .error = {}, .problem = {}};
                    }
                    break;
                }
                if (made.name.empty()) {
                    unlink(temp.c_str());
                }
            }
        }
    } else {
        for (int i = 1; i <= tries; ++i) {
            std::string candidate =
                i == 1 ? std::string{name} : std::format("{} {}{}", stem, i, extension);
            const std::filesystem::path path = directory / candidate;
            const int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, mode);
            if (fd < 0) {
                if (errno == EEXIST) {
                    continue;
                }
                made.error = last_error();
                break;
            }
            std::uint64_t written = 0;
            std::error_code error = copy_into(fd, written);
            if (close(fd) != 0 && !error) {
                error = last_error();
            }
            if (error) {
                unlink(path.c_str());
                made.error = error;
            } else {
                made = {.name = std::move(candidate), .error = {}};
            }
            break;
        }
    }
    if (source >= 0) {
        close(source);
    }
    return made;
}

std::string_view image_extension(std::span<const std::byte> head) noexcept {
    const auto starts = [head](std::size_t at, std::string_view magic) {
        return head.size() >= at + magic.size() &&
               std::ranges::equal(
                   head.subspan(at, magic.size()), magic,
                   [](std::byte byte, char want) { return byte == static_cast<std::byte>(want); });
    };
    using namespace std::string_view_literals;
    if (starts(0, "\x89PNG\r\n\x1a\n"sv)) {
        return ".png";
    }
    if (starts(0, "\xff\xd8\xff"sv)) {
        return ".jpg";
    }
    if (starts(0, "GIF87a"sv) || starts(0, "GIF89a"sv)) {
        return ".gif";
    }
    if (starts(0, "RIFF"sv) && starts(8, "WEBP"sv)) {
        return ".webp";
    }
    if (starts(4, "ftypavif"sv) || starts(4, "ftypavis"sv)) {
        return ".avif";
    }
    if (starts(0, "\xff\x0a"sv) || starts(0, "\0\0\0\x0cJXL \r\n\x87\n"sv)) {
        return ".jxl";
    }
    if (starts(0, "II*\0"sv) || starts(0, "II+\0"sv) || starts(0, "MM\0*"sv) ||
        starts(0, "MM\0+"sv)) {
        return ".tif";
    }
    return {};
}

Saved save_stream(const std::filesystem::path& directory, int source, std::string_view stem,
                  Saving kind, const core::CancelToken& token, const SaveLimits& limits,
                  const std::filesystem::path& mount_table) {
    if (is_phone_path(read_proc_file(mount_table), directory)) {
        return {.name = {},
                .problem = SaveProblem::refused,
                .error = std::make_error_code(std::errc::read_only_file_system),
                .why = phone_read_only_text()};
    }
    using Clock = std::chrono::steady_clock;
    const Clock::time_point deadline = Clock::now() + limits.time;
    constexpr std::size_t head_size = 12;
    Draft draft;
    std::string head;  // the first bytes, until the file is open
    std::string_view extension = kind == Saving::text ? ".txt" : "";
    // The type is known from the head: the file opens and takes it.
    const auto start = [&]() -> std::optional<Saved> {
        if (kind == Saving::image) {
            extension = image_extension(std::as_bytes(std::span{head}));
            if (extension.empty()) {
                return problem(SaveProblem::not_a_picture);
            }
        }
        std::error_code error = draft.open(directory);
        if (!error) {
            error = draft.write(head);
        }
        if (error) {
            return problem(SaveProblem::failed, error);
        }
        return std::nullopt;
    };
    std::array<char, 65536> buffer{};
    std::size_t total = 0;
    for (;;) {
        if (token.cancelled()) {
            return problem(SaveProblem::failed,
                           std::make_error_code(std::errc::operation_canceled));
        }
        const auto left = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now());
        if (left.count() <= 0) {
            return problem(SaveProblem::too_slow);
        }
        // A while at most, to look at the token again.
        pollfd ready{.fd = source, .events = POLLIN, .revents = 0};
        const int polled =
            poll(&ready, 1, static_cast<int>(std::min<std::int64_t>(left.count(), 200)));
        if (polled == 0 || (polled < 0 && errno == EINTR)) {
            continue;
        }
        const ssize_t got = polled < 0 ? -1 : read(source, buffer.data(), buffer.size());
        if (got < 0) {
            if (errno == EAGAIN || errno == EINTR) {
                continue;
            }
            return problem(SaveProblem::failed, last_error());
        }
        if (got == 0) {
            break;
        }
        total += static_cast<std::size_t>(got);
        if (total > limits.max_bytes) {
            return problem(SaveProblem::too_large);
        }
        const std::string_view bytes{buffer.data(), static_cast<std::size_t>(got)};
        if (draft.is_open()) {
            if (const std::error_code error = draft.write(bytes)) {
                return problem(SaveProblem::failed, error);
            }
            continue;
        }
        head.append(bytes);
        if (head.size() >= head_size) {
            if (std::optional<Saved> failed = start()) {
                return std::move(*failed);
            }
        }
    }
    if (total == 0) {
        return problem(SaveProblem::empty);
    }
    if (!draft.is_open()) {
        if (std::optional<Saved> failed = start()) {
            return std::move(*failed);
        }
    }
    return draft.publish(directory, stem, extension);
}

Saved save_text(const std::filesystem::path& directory, std::string_view text,
                std::string_view stem, const std::filesystem::path& mount_table) {
    if (is_phone_path(read_proc_file(mount_table), directory)) {
        return {.name = {},
                .problem = SaveProblem::refused,
                .error = std::make_error_code(std::errc::read_only_file_system),
                .why = phone_read_only_text()};
    }
    if (text.empty()) {
        return problem(SaveProblem::empty);
    }
    Draft draft;
    std::error_code error = draft.open(directory);
    if (!error) {
        error = draft.write(text);
    }
    if (error) {
        return problem(SaveProblem::failed, error);
    }
    return draft.publish(directory, stem, ".txt");
}

std::vector<std::string> templates_in(const std::filesystem::path& directory) {
    std::vector<std::string> names;
    std::error_code error;
    for (std::filesystem::directory_iterator it{directory, error}, end; !error && it != end;
         it.increment(error)) {
        const std::filesystem::directory_entry& entry = *it;
        std::string name = entry.path().filename().string();
        std::error_code ignored;
        if (name.starts_with('.') || name.ends_with('~') || !entry.is_regular_file(ignored)) {
            continue;
        }
        names.push_back(std::move(name));
    }
    std::ranges::sort(names);
    return names;
}

std::optional<std::uint64_t> mount_of(const std::filesystem::path& path, std::error_code& error) {
    struct statx info{};
    if (statx(AT_FDCWD, path.c_str(), 0, STATX_MNT_ID, &info) != 0) {
        error = last_error();
        return std::nullopt;
    }
    if ((info.stx_mask & STATX_MNT_ID) != 0) {
        return info.stx_mnt_id;
    }
    return (std::uint64_t{info.stx_dev_major} << 32U) | info.stx_dev_minor;
}

namespace {

// Opens below, not empty, step by step from root; access is for the last folder. one_disk: all of
// them must be on root's.
int open_steps(int root, const std::filesystem::path& below, int access, bool one_disk,
               std::error_code& error) {
    struct stat top{};
    if (fstat(root, &top) != 0) {
        error = last_error();
        return -1;
    }
    int at = root;
    for (auto part = below.begin(); part != below.end() && !error; ++part) {
        const int how = std::next(part) == below.end() ? access : O_PATH;
        const int next =
            *part == ".." ? -1
                          : openat(at, part->c_str(), O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW | how);
        struct stat info{};
        if (next < 0 || fstat(next, &info) != 0) {
            error =
                *part == ".." ? std::make_error_code(std::errc::invalid_argument) : last_error();
        } else if (one_disk && info.st_dev != top.st_dev) {
            error = std::make_error_code(std::errc::cross_device_link);
        }
        if (at != root) {
            close(at);
        }
        at = next;
    }
    if (error && at >= 0) {
        close(at);
        at = -1;
    }
    return at;
}

}  // namespace

int open_below(const std::filesystem::path& root, const std::filesystem::path& folder,
               std::error_code& error) {
    const bool whole = root.empty() || folder.native().size() <= root.native().size();
    const int top = open(whole ? folder.c_str() : root.c_str(),
                         O_DIRECTORY | O_CLOEXEC | (whole ? O_RDONLY : O_PATH));
    if (top < 0) {
        error = last_error();
    }
    if (whole || error) {
        return top;
    }
    const int at = open_steps(top, folder.lexically_relative(root), O_RDONLY, true, error);
    close(top);
    return at;
}

int open_to_read(int at) {
    // Through /proc, which needs only the right to read it, as opening it by name did: "." would
    // need the right to enter it too (an empty folder of someone else's, r--).
    constexpr int flags = O_RDONLY | O_DIRECTORY | O_CLOEXEC;
    const int fd = open(std::format("/proc/self/fd/{}", at).c_str(), flags);
    return fd < 0 && errno == ENOENT ? openat(at, ".", flags) : fd;  // no /proc
}

std::unordered_set<std::string> strangers_of(const TransferRequest& request) {
    std::unordered_set<std::string> strangers;
    for (const std::filesystem::path& stranger : request.strangers) {
        strangers.insert(stranger.native());
    }
    return strangers;
}

bool Gone::operator()(const std::filesystem::path& path) {
    struct stat info{};
    if (lstat(path.c_str(), &info) == 0 || errno != ENOENT) {
        return false;
    }
    const std::filesystem::path folder = path.parent_path();
    const auto [it, added] = folders_.try_emplace(folder.native());
    if (added) {
        it->second = lstat(folder.c_str(), &info) == 0 && !missing_mount(fstab_, folder);
    }
    return it->second;
}

std::vector<std::string> photos_of(std::string_view xmp) {
    constexpr std::string_view suffix = ".xmp";
    if (!xmp.ends_with(suffix)) {
        return {};
    }
    const std::string_view photo = xmp.substr(0, xmp.size() - suffix.size());
    std::vector<std::string> photos{folded(photo)};
    const auto [stem, extension] = split_last_extension(photo);
    const std::size_t digits = stem.find_last_not_of("0123456789");
    if (digits != std::string_view::npos && digits > 0 && stem[digits] == '_' &&
        stem.size() - digits > 2) {
        photos.push_back(folded(std::format("{}{}", stem.substr(0, digits), extension)));
    }
    return photos;
}

std::vector<std::string> names_at(int at, std::error_code& error) {
    std::vector<std::string> names;
    const int fd = open_to_read(at);
    DIR* const dir = fd < 0 ? nullptr : fdopendir(fd);
    if (dir == nullptr) {
        error = last_error();
        if (fd >= 0) {
            close(fd);
        }
        return names;
    }
    const auto started = std::chrono::steady_clock::now();
    errno = 0;
    while (const dirent* const entry = readdir(dir)) {
        const std::string_view name{entry->d_name};
        if (name != "." && name != "..") {
            names.emplace_back(name);
        }
        errno = 0;
    }
    if (errno != 0) {
        error = last_error();
    } else if (const std::error_code cut = cut_listing(started, dirfd(dir))) {
        error = cut;
    }
    closedir(dir);
    return names;
}

std::vector<std::string> names_in(const std::filesystem::path& directory, std::error_code& error) {
    std::vector<std::string> names;
    const auto started = std::chrono::steady_clock::now();
    for (std::filesystem::directory_iterator it{directory, error}, end; !error && it != end;
         it.increment(error)) {
        const std::filesystem::directory_entry& entry = *it;
        names.push_back(entry.path().filename().string());
    }
    if (!error) {
        error = cut_listing(started, directory);
    }
    return names;
}

OpenFolders::OpenFolders(const std::filesystem::path& source, std::optional<dev_t> disk)
    : source_{::open(source.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC)}, disk_{disk} {
    if (source_ < 0) {
        unopened_ = last_error();
    }
}

OpenFolders::OpenFolders(int source, std::optional<dev_t> disk) : source_{source}, disk_{disk} {}

OpenFolders::~OpenFolders() {
    for (const int fd : {source_, last_}) {
        if (fd >= 0) {
            close(fd);
        }
    }
}

int OpenFolders::open(const std::string& folder, std::error_code& error) const {
    if (source_ < 0) {
        error = unopened_;
        return -1;
    }
    const int at = open_steps(source_, folder, O_PATH, false, error);
    struct stat info{};
    if (at >= 0 && disk_ && (fstat(at, &info) != 0 || info.st_dev != *disk_)) {
        error = std::make_error_code(std::errc::cross_device_link);
        close(at);
        return -1;
    }
    return at;
}

int OpenFolders::at(const std::string& folder, std::error_code& error) {
    if (folder.empty()) {
        error = unopened_;
        return source_;
    }
    if (last_ < 0 || name_ != folder) {
        if (last_ >= 0) {
            close(last_);
        }
        last_ = open(folder, error);
        name_ = folder;
    }
    return last_;
}

std::vector<SourceItems> by_disk(const std::vector<std::filesystem::path>& paths) {
    std::vector<SourceItems> folders;
    std::unordered_map<std::string, std::size_t> places;
    for (const std::filesystem::path& path : paths) {
        std::filesystem::path folder = path.parent_path();
        const auto [it, added] = places.try_emplace(folder.string(), folders.size());
        if (added) {
            folders.push_back({.folder = std::move(folder), .names = {}});
        }
        folders[it->second].names.push_back(path.filename().string());
    }

    // A disk mounted in two places has a trash in each, and no rename goes between them.
    using Disk = std::pair<dev_t, std::uint64_t>;
    std::map<Disk, std::filesystem::path> shared;  // the deepest folder above all
    std::vector<std::optional<Disk>> disks;
    for (const SourceItems& items : folders) {
        struct stat info{};
        std::error_code unknown;
        const std::optional<std::uint64_t> mount = mount_of(items.folder, unknown);
        // Where "a/../b" is cannot be told from its text.
        if (!mount || items.folder != items.folder.lexically_normal() ||
            stat(items.folder.c_str(), &info) != 0) {
            disks.emplace_back();
            continue;
        }
        const Disk disk{info.st_dev, *mount};
        disks.emplace_back(disk);
        const auto [it, added] = shared.try_emplace(disk, items.folder);
        if (!added) {
            std::filesystem::path common;
            const auto end = std::ranges::mismatch(it->second, items.folder).in1;
            for (auto part = it->second.begin(); part != end; ++part) {
                common /= *part;
            }
            it->second = std::move(common);
        }
    }

    std::vector<SourceItems> requests;
    std::map<Disk, std::size_t> request_of;
    for (std::size_t i = 0; i < folders.size(); ++i) {
        SourceItems& items = folders[i];
        bool alone = !disks[i];
        if (!alone) {
            const std::filesystem::path& top = shared.at(*disks[i]);
            for (std::filesystem::path at = items.folder; !alone && at != top;
                 at = at.parent_path()) {
                struct stat info{};
                alone = lstat(at.c_str(), &info) != 0 || S_ISLNK(info.st_mode);
            }
        }
        if (alone) {
            requests.push_back(std::move(items));
            continue;
        }
        const std::filesystem::path& top = shared.at(*disks[i]);
        const auto [it, added] = request_of.try_emplace(*disks[i], requests.size());
        if (added) {
            requests.push_back({.folder = top, .names = {}});
        }
        const std::filesystem::path below = items.folder.lexically_relative(top);
        for (std::string& name : items.names) {
            requests[it->second].names.push_back(below == "." ? std::move(name)
                                                              : (below / name).string());
        }
    }
    return requests;
}

Picked by_folder(const std::filesystem::path& source, const std::vector<std::string>& names,
                 const std::optional<std::string>& stays) {
    Picked picked;
    const auto refuse = [&picked](const std::string& name, std::errc why) {
        picked.errors.push_back(std::format("{}: {}", name, std::make_error_code(why).message()));
    };
    std::vector<std::string> paths;
    paths.reserve(names.size());
    for (const std::string& name : names) {
        std::string path =
            name.contains('/') ? std::filesystem::path{name}.lexically_normal().string() : name;
        if (path.ends_with('/')) {
            path.pop_back();
        }
        if (path.empty() || path == "." || path == ".." || path.starts_with('/') ||
            path.starts_with("../")) {
            refuse(name, std::errc::invalid_argument);
        } else {
            paths.push_back(std::move(path));
        }
    }

    const auto parent_of = [](std::string_view path) {
        const std::size_t slash = path.rfind('/');
        return slash == std::string_view::npos ? std::string_view{} : path.substr(0, slash);
    };
    std::unordered_map<std::string_view, bool> links;  // each folder looked at once
    const auto through_link = [&](std::string_view folder) {
        const auto [it, added] = links.try_emplace(folder, false);
        for (; added && !it->second && !folder.empty(); folder = parent_of(folder)) {
            struct stat info{};
            it->second = lstat((source / folder).c_str(), &info) == 0 && S_ISLNK(info.st_mode);
        }
        return it->second;
    };

    struct Rejected {
        std::errc error;
        bool stat_failed;
    };

    const std::unordered_set<std::string_view> named{paths.begin(), paths.end()};
    std::unordered_map<std::string_view, std::expected<std::size_t, Rejected>> places;
    for (const std::string& path : paths) {
        const std::string_view folder = parent_of(path);
        if (through_link(folder)) {
            refuse(path, std::errc::not_a_directory);
            continue;
        }
        bool within = false;
        for (std::string_view above = folder; !above.empty() && !within; above = parent_of(above)) {
            within = named.contains(above) && parent_of(above) != stays;
        }
        if (within) {
            continue;
        }
        const auto [it, added] = places.try_emplace(folder, picked.folders.size());
        if (added) {
            struct stat info{};
            if (stat((source / folder).c_str(), &info) != 0) {
                it->second = std::unexpected{
                    Rejected{.error = static_cast<std::errc>(errno), .stat_failed = true}};
            } else if (picked.disk.value_or(info.st_dev) != info.st_dev) {
                it->second = std::unexpected{
                    Rejected{.error = std::errc::cross_device_link, .stat_failed = false}};
            } else {
                picked.disk = info.st_dev;
                picked.folders.push_back({.folder = std::string{folder}, .names = {}});
            }
        }
        if (!it->second) {
            refuse(path, it->second.error().error);
            if (it->second.error().stat_failed) {
                picked.stat_failed.push_back(path);
            }
            continue;
        }
        picked.folders[*it->second].names.push_back(
            folder.empty() ? path : path.substr(folder.size() + 1));
    }
    return picked;
}

SidecarIndex::SidecarIndex(std::span<const std::string> names) {
    constexpr std::string_view xmp = ".xmp";
    std::unordered_set<std::string_view> present;  // filled at the first duplicate
    for (const std::string& candidate : names) {
        const std::string_view view{candidate};
        if (!view.ends_with(xmp)) {
            continue;
        }
        const std::string_view base = view.substr(0, view.size() - xmp.size());
        photos_[std::string{base}].push_back(view);
        // A duplicate's: stem, "_", two digits or more, the extension, the photo being stem and
        // extension; unless a file has the duplicate's name ("IMG_1234.CR2" next to "IMG.CR2"):
        // then the sidecar is that file's.
        const auto [stem, extension] = split_last_extension(base);
        const std::size_t mark = stem.rfind('_');
        if (extension.empty() || mark == std::string_view::npos || mark == 0 ||
            stem.size() - mark < 3 ||
            !std::ranges::all_of(
                stem.substr(mark + 1), [](char c) { return c >= '0' && c <= '9'; })) {
            continue;
        }
        if (present.empty()) {
            present.insert(names.begin(), names.end());
        }
        if (!present.contains(base)) {
            photos_[std::format("{}{}", stem.substr(0, mark), extension)].push_back(view);
        }
    }
}

std::vector<std::string> SidecarIndex::of(std::string_view name) const {
    std::vector<std::string> sidecars;
    const auto it = photos_.find(name);
    if (name.ends_with(".xmp") || it == photos_.end()) {
        return sidecars;
    }
    sidecars.assign(it->second.begin(), it->second.end());
    std::ranges::sort(sidecars);
    return sidecars;
}

std::vector<std::string> sidecars_of(std::span<const std::string> names, std::string_view name) {
    constexpr std::string_view xmp = ".xmp";
    std::vector<std::string> sidecars;
    if (name.ends_with(xmp)) {
        return sidecars;
    }
    const auto [stem, extension] = split_last_extension(name);
    for (const std::string& candidate : names) {
        const std::string_view view{candidate};
        if (!view.ends_with(xmp)) {
            continue;
        }
        const std::string_view base = view.substr(0, view.size() - xmp.size());
        if (base == name) {
            sidecars.push_back(candidate);
            continue;
        }
        // A duplicate: stem, "_", two digits or more, the extension; unless a file has that name
        // ("IMG_1234.CR2" next to "IMG.CR2"): then the sidecar is that file's.
        if (extension.empty() || !base.starts_with(stem) || !base.ends_with(extension) ||
            base.size() < stem.size() + extension.size() + 3 || base[stem.size()] != '_') {
            continue;
        }
        const std::string_view number =
            base.substr(stem.size() + 1, base.size() - stem.size() - 1 - extension.size());
        if (number.size() < 2 ||
            !std::ranges::all_of(number, [](char c) { return c >= '0' && c <= '9'; }) ||
            std::ranges::find(names, base) != names.end()) {
            continue;
        }
        sidecars.push_back(candidate);
    }
    std::ranges::sort(sidecars);
    return sidecars;
}

std::string sidecar_name(std::string_view sidecar, std::string_view from, std::string_view to) {
    constexpr std::string_view xmp = ".xmp";
    if (sidecar == std::string{from} + std::string{xmp}) {
        return std::string{to} + std::string{xmp};
    }
    // A duplicate: the number between the stem and the extension stays.
    const auto [stem, extension] = split_last_extension(from);
    const auto [new_stem, new_extension] = split_last_extension(to);
    const std::string_view number = sidecar.substr(
        stem.size() + 1, sidecar.size() - xmp.size() - extension.size() - stem.size() - 1);
    return std::string{new_stem} + "_" + std::string{number} + std::string{new_extension} +
           std::string{xmp};
}

std::vector<std::pair<std::string, std::string>> sidecar_renames(std::span<const std::string> names,
                                                                 std::string_view from,
                                                                 std::string_view to) {
    std::vector<std::pair<std::string, std::string>> renames;
    if (from == to) {
        return renames;
    }
    for (std::string& sidecar : sidecars_of(names, from)) {
        std::string renamed = sidecar_name(sidecar, from, to);
        renames.emplace_back(std::move(sidecar), std::move(renamed));
    }
    return renames;
}

std::vector<std::pair<std::string, std::string>> sidecar_renames(const SidecarIndex& sidecars,
                                                                 std::string_view from,
                                                                 std::string_view to) {
    std::vector<std::pair<std::string, std::string>> renames;
    if (from == to) {
        return renames;
    }
    for (std::string& sidecar : sidecars.of(from)) {
        std::string renamed = sidecar_name(sidecar, from, to);
        renames.emplace_back(std::move(sidecar), std::move(renamed));
    }
    return renames;
}

Renamed rename_entry(const std::filesystem::path& directory, const std::string& from,
                     const std::string& to, const std::filesystem::path& mount_table) {
    Renamed result;
    if (from == to) {
        return result;
    }
    const std::string mounts = read_proc_file(mount_table);
    if (is_phone_path(mounts, directory) || is_phone_path(mounts, directory / from, false) ||
        is_phone_path(mounts, directory / to, false)) {
        result.error = std::make_error_code(std::errc::read_only_file_system);
        result.problem = phone_read_only_text();
        return result;
    }
    struct stat info{};
    if (lstat((directory / from).c_str(), &info) != 0) {
        result.error = last_error();
        result.problem = core::trf("Cannot rename {}: {}", from, result.error.message());
        return result;
    }

    std::vector<std::string> names;  // the folder's listing, for sidecars or a change of case
    std::vector<std::pair<std::string, std::string>> sidecars;
    if (S_ISREG(info.st_mode)) {
        names = listing(directory, result.error);
        if (result.error) {  // its sidecars cannot be told
            result.problem = core::trf("Cannot rename {}: {}", from, result.error.message());
            return result;
        }
        sidecars = sidecar_renames(names, from, to);
        for (const auto& [old_name, new_name] : sidecars) {
            if (taken(directory / new_name) && !case_change(directory, names, old_name, new_name)) {
                result.error = std::make_error_code(std::errc::file_exists);
                result.problem = core::trf("{} already exists", new_name);
                return result;
            }
        }
    }

    std::string stranded;
    result.error = rename_or_recase(directory, names, from, to, stranded);
    if (result.error) {
        result.problem = result.error == std::errc::file_exists
                             ? core::trf("{} already exists", to)
                             : core::trf("Cannot rename {}: {}", from, result.error.message());
        if (!stranded.empty()) {
            result.problem = core::trf("{}; {}", result.problem, stranded);
        }
        return result;
    }
    for (const auto& [old_name, new_name] : sidecars) {
        std::string left;
        if (const std::error_code error =
                rename_or_recase(directory, names, old_name, new_name, left)) {
            if (result.problem.empty()) {
                result.problem =
                    core::trf("Renamed, but {} could not follow: {}", old_name, error.message());
            }
            if (!left.empty()) {
                result.problem = core::trf("{}; {}", result.problem, left);
            }
            continue;
        }
        ++result.sidecars;
    }
    return result;
}

std::error_code place_new_at(int from_dir, const char* from, int to_dir, const char* to) {
    if (renameat2(from_dir, from, to_dir, to, RENAME_NOREPLACE) == 0) {
        return {};
    }
    if (!no_rename_noreplace(errno)) {
        return last_error();
    }
    return place_new_at_without_noreplace(from_dir, from, to_dir, to);
}

std::error_code place_new_at_without_noreplace(int from_dir, const char* from, int to_dir,
                                               const char* to) {
    struct stat info{};
    if (fstatat(from_dir, from, &info, AT_SYMLINK_NOFOLLOW) != 0) {
        return last_error();
    }
    if (!S_ISDIR(info.st_mode)) {
        if (linkat(from_dir, from, to_dir, to, 0) == 0) {
            unlinkat(from_dir, from, 0);  // placed: a name left behind is only its second one
            return {};
        }
        if (errno == EEXIST) {
            return last_error();
        }
        // No hard links here, said in many ways (EPERM, EOPNOTSUPP, ENOTSUPP from NFS, EACCES or
        // EIO from some servers): the check and rename below.
    }
    // Another program could still slip an entry in between; there is no better way there.
    struct statx existing{};
    if (statx(to_dir, to, AT_SYMLINK_NOFOLLOW | AT_STATX_FORCE_SYNC, 0, &existing) == 0) {
        return std::make_error_code(std::errc::file_exists);
    }
    if (errno != ENOENT) {
        return last_error();
    }
    return renameat(from_dir, from, to_dir, to) == 0 ? std::error_code{} : last_error();
}

VerifiedWrite verify_written_file(int dir, const char* name, std::uint64_t written) {
    struct stat landed{};
    if (::fstatat(dir, name, &landed, AT_SYMLINK_NOFOLLOW) != 0) {
        const std::error_code code = last_error();
        return {.error = code, .problem = code.message()};
    }
    if (!S_ISREG(landed.st_mode)) {
        return {.error = std::make_error_code(std::errc::io_error),
                .problem = core::tr("not a file after writing")};
    }
    if (landed.st_size == 0 && written > 0) {
        // Servers such as WebDAV without getcontentlength report size 0; keep the file.
        return {.error = std::make_error_code(std::errc::io_error),
                .problem = core::tr("size reported as 0; could not verify the written file"),
                .kept = true};
    }
    if (!std::cmp_equal(landed.st_size, written)) {
        ::unlinkat(dir, name, 0);
        return {.error = std::make_error_code(std::errc::io_error),
                .problem = core::trf("not the size written ({} instead of {} bytes)",
                                     static_cast<std::uint64_t>(std::max<off_t>(landed.st_size, 0)),
                                     written)};
    }
    return {};
}

}  // namespace nordend::fs
