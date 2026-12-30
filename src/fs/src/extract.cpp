#include "nordend/fs/extract.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <format>
#include <fstream>
#include <linux/openat2.h>
#include <memory>
#include <optional>
#include <random>
#include <ranges>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <system_error>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "names.hpp"
#include "nordend/archive/archive.hpp"
#include "nordend/core/file.hpp"
#include "nordend/core/i18n.hpp"
#include "nordend/fs/archive_folder.hpp"
#include "nordend/fs/measure.hpp"
#include "nordend/fs/operations.hpp"
#include "nordend/fs/origin.hpp"
#include "nordend/fs/places.hpp"

namespace nordend::fs {
namespace {

constexpr std::string_view kStaging = ".nordend-extract-";  // hidden, recognisable
constexpr int kMostNames = 1000;                            // "x 2" … tried before giving up
constexpr int kMostLinks = 40;  // followed on the way to one folder, as the kernel does
// Parts of link targets walked in one extraction, against an archive made to stall it.
constexpr std::size_t kMostParts = 4'000'000;

constexpr std::uint64_t saturating_add(std::uint64_t a, std::uint64_t b) noexcept {
    return a > UINT64_MAX - b ? UINT64_MAX : a + b;
}

std::string errno_text(int error) {
    return std::error_code{error, std::generic_category()}.message();
}

// A descriptor closed when it goes.
class Fd {
public:
    explicit Fd(int fd = -1) noexcept : fd_{fd} {}

    ~Fd() {
        if (fd_ >= 0) {
            ::close(fd_);
        }
    }

    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;

    Fd(Fd&& other) noexcept : fd_{std::exchange(other.fd_, -1)} {}

    Fd& operator=(Fd&& other) noexcept {
        if (this != &other) {
            if (fd_ >= 0) {
                ::close(fd_);
            }
            fd_ = std::exchange(other.fd_, -1);
        }
        return *this;
    }

    [[nodiscard]] int get() const noexcept { return fd_; }

    // close() now, with its result: NFS and FUSE may tell a write error only here.
    int close_now() noexcept { return ::close(std::exchange(fd_, -1)); }

private:
    int fd_;
};

// openat2 with nothing allowed to lead out of dir: no "..", no absolute path, no symbolic link
// (one made earlier included), no /proc magic, no other mount. -1 with errno on a refusal.
int open_beneath(int dir, const char* name, std::uint64_t flags, std::uint64_t mode = 0) {
    open_how how{};
    how.flags = flags | O_CLOEXEC | O_NOFOLLOW;
    how.mode = mode;
    how.resolve = RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS | RESOLVE_NO_MAGICLINKS | RESOLVE_NO_XDEV;
    for (;;) {
        const long fd = ::syscall(SYS_openat2, dir, name, &how, sizeof(how));
        if (fd < 0 && errno == EINTR) {
            continue;
        }
        return static_cast<int>(fd);
    }
}

// What name leads to under dir, symbolic links followed, but never out of dir: EXDEV for a link
// that leads above dir or to an absolute path. An O_PATH descriptor, or -1 with errno.
int resolve_beneath(int dir, const char* name) {
    open_how how{};
    how.flags = O_PATH | O_CLOEXEC;
    how.resolve = RESOLVE_BENEATH | RESOLVE_NO_MAGICLINKS | RESOLVE_NO_XDEV;
    for (;;) {
        const long fd = ::syscall(SYS_openat2, dir, name, &how, sizeof(how));
        if (fd < 0 && errno == EINTR) {
            continue;
        }
        return static_cast<int>(fd);
    }
}

// Whether the file open at fd is a regular file of size bytes.
bool has_size(int fd, std::uint64_t size) {
    struct stat info{};
    return ::fstat(fd, &info) == 0 && S_ISREG(info.st_mode) && std::cmp_equal(info.st_size, size);
}

// "a/b/c" -> {"a/b", "c"}; "c" -> {"", "c"}.
std::pair<std::string, std::string> split(const std::string& path) {
    const std::size_t slash = path.rfind('/');
    if (slash == std::string::npos) {
        return {"", path};
    }
    return {path.substr(0, slash), path.substr(slash + 1)};
}

// "a/b" and "c" -> "a/b/c"; "" and "c" -> "c".
std::string join(std::string_view folder, std::string_view name) {
    return folder.empty() ? std::string{name} : std::format("{}/{}", folder, name);
}

// Folders inside the staging folder, made as needed and opened one part at a time beneath it.
class Folders {
public:
    explicit Folders(int root) : root_{root} {}

    // The folder at path ("" for the root), made with its parents when missing; -1 with errno.
    int open(const std::string& path) {
        if (path.empty()) {
            return root_;
        }
        if (path == last_path_ && last_.get() >= 0) {
            return last_.get();
        }
        Fd current;
        int at = root_;
        std::size_t start = 0;
        while (start <= path.size()) {
            const std::size_t slash = std::min(path.find('/', start), path.size());
            const std::string part = path.substr(start, slash - start);
            start = slash + 1;
            if (::mkdirat(at, part.c_str(), 0777) != 0 && errno != EEXIST) {
                return -1;
            }
            Fd next{open_beneath(at, part.c_str(), O_RDONLY | O_DIRECTORY)};
            if (next.get() < 0) {
                return -1;  // a file or a link where a folder is: never followed
            }
            current = std::move(next);
            at = current.get();
        }
        last_ = std::move(current);
        last_path_ = path;
        return last_.get();
    }

private:
    int root_;
    Fd last_;  // the last folder opened, kept: entries come folder by folder
    std::string last_path_;
};

// The archive's permission bits as Nordend keeps them: no setuid, setgid or sticky; readable
// (folders also searchable and writable) by the owner.
mode_t file_mode(std::uint32_t mode) {
    const auto bits = static_cast<mode_t>(mode & 0777U);
    return (bits == 0 ? 0644 : bits) | S_IRUSR;
}

constexpr mode_t kAnyExecute = S_IXUSR | S_IXGRP | S_IXOTH;

mode_t folder_mode(std::uint32_t mode) {
    const auto bits = static_cast<mode_t>(mode & 0777U);
    return (bits == 0 ? 0755 : bits) | S_IRWXU;
}

std::array<timespec, 2> times_of(std::int64_t mtime) {
    const timespec when{.tv_sec = static_cast<time_t>(mtime), .tv_nsec = 0};
    return {when, when};
}

// A symbolic link's target is kept when, followed from the link's folder inside what is
// extracted (top: the first part of the link's path), it stays there: relative, never above top.
// Read as text only: a part of the target can be another link from the archive, so once all the
// links are made the kernel has the last word (Extractor::drop_links_not_inside).
bool link_stays_inside(const std::string& link_path, const std::string& target) {
    if (target.empty() || target.starts_with('/') || target.find('\0') != std::string::npos) {
        return false;
    }
    std::vector<std::string_view> parts;
    const auto [folder, name] = split(link_path);
    std::string_view rest = folder;
    while (!rest.empty()) {
        const std::size_t slash = std::min(rest.find('/'), rest.size());
        parts.push_back(rest.substr(0, slash));
        rest = slash < rest.size() ? rest.substr(slash + 1) : std::string_view{};
    }
    std::string_view walk = target;
    while (!walk.empty()) {
        const std::size_t slash = std::min(walk.find('/'), walk.size());
        const std::string_view part = walk.substr(0, slash);
        walk = slash < walk.size() ? walk.substr(slash + 1) : std::string_view{};
        if (part.empty() || part == ".") {
            continue;
        }
        if (part == "..") {
            if (parts.size() <= 1) {
                return false;  // above the top item
            }
            parts.pop_back();
        } else {
            parts.push_back(part);
        }
    }
    return true;
}

// One thing to make: its path under the staging folder and the archive's entry (null: a folder
// made up from the names under it).
struct Item {
    std::string out;
    std::string inner;  // its clean path in the archive
    const archive::Entry* entry{nullptr};
};

// An item asked for: its name in the archive's folder (or extract_into), and under the staging
// folder.
struct Top {
    std::string name;
    std::string out;
};

class Extractor {
public:
    Extractor(const TransferRequest& request, const core::CancelToken& token,
              const TransferCallbacks& callbacks)
        : request_{request}, token_{token}, callbacks_{callbacks} {}

    TransferResult run() {
        const std::optional<ArchiveLocation> where = find_archive(request_.source);
        if (!where) {
            result_.refused = core::tr("Not inside an archive");
            return std::move(result_);
        }
        tree_ = archive_tree(where->archive, nullptr, [this] { return token_.cancelled(); });
        if (token_.cancelled()) {
            result_.cancelled = true;
            return std::move(result_);
        }
        if (tree_->failure() != archive::Failure::none && tree_->folder("") != nullptr &&
            tree_->folder("")->empty()) {
            result_.refused =
                core::trf("The archive cannot be read: {}", core::tr(tree_->detail().c_str()));
            return std::move(result_);
        }
        if (find_archive(request_.destination)) {
            result_.refused = core::tr("Nothing inside an archive can be changed");
            return std::move(result_);
        }
        const std::string mounts = read_proc_file(request_.mount_table);
        if (is_phone_path(mounts, request_.destination)) {
            result_.refused = phone_read_only_text();
            return std::move(result_);
        }
        if (tree_->failure() != archive::Failure::none) {
            result_.errors.push_back(
                core::trf("the archive is damaged: {}", core::tr(tree_->detail().c_str())));
        }
        gather(*where);
        // A program comes out carrying where its archive came from, so Enter asks before it
        // first runs (issue #65): the browser's URL when the archive has one, else a mark that
        // says nothing about where the archive is.
        origin_ = origin_of(where->archive).value_or(std::string{kExtractedOrigin});
        if (!check(where->archive)) {
            return std::move(result_);
        }
        if (const std::optional<FstabMount> missing =
                missing_mount(request_.fstab, request_.destination)) {
            result_.refused = unmounted_text(*missing);
            return std::move(result_);
        }
        // The folder chosen is followed as a copy follows it (a link to another disk); what is
        // made under it never is.
        destination_ = Fd{::open(request_.destination.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC)};
        if (destination_.get() < 0) {
            result_.refused =
                std::format("{}: {}", request_.destination.string(), errno_text(errno));
            return std::move(result_);
        }
        struct stat info{};
        const std::string mount_type = ::fstat(destination_.get(), &info) == 0
                                           ? mount_type_of(mounts, info.st_dev)
                                           : std::string{};
        windows_names_ = windows_names(mount_type);
        copies_only_ = takes_copies_only(mount_type);
        if (windows_names_) {
            fit_names();
        }
        if (!make_staging()) {
            return std::move(result_);
        }
        extract(where->archive);
        if (token_.cancelled()) {
            result_.cancelled = true;
        } else {
            publish();
            if (request_.whole_archive && tree_->left_out() > 0) {
                const std::size_t out = tree_->left_out();
                const std::string archive = where->archive.filename().string();
                const std::string warning =
                    core::trnf("{} entry with unsafe names left out",
                               "{} entries with unsafe names left out", out, out);
                result_.warnings.push_back(
                    archive.empty() ? warning : std::format("{}: {}", archive, warning));
            }
        }
        std::error_code ignored;
        std::filesystem::remove_all(request_.destination / staging_name_, ignored);
        return std::move(result_);
    }

private:
    // What is asked for: every entry at or under each name, its path made relative to the
    // folder the names are in (and put inside extract_into).
    void gather(const ArchiveLocation& where) {
        prefix_ = where.inner.empty() ? std::string{} : where.inner + "/";
        for (const std::string& name : request_.names) {
            const std::optional<std::string> clean = clean_inner_path(prefix_ + name);
            if (!clean || clean->empty()) {
                result_.errors.push_back(core::trf("{}: not in the archive", name));
                continue;
            }
            if (request_.extract_into.empty()) {
                tops_.push_back({.name = name, .out = clean->substr(prefix_.size())});
            }
            bool found = false;
            tree_->each_under(*clean, [&](const std::string& path, const archive::Entry* entry) {
                found = true;
                std::string out = path.substr(prefix_.size());
                if (!request_.extract_into.empty()) {
                    out.insert(0, request_.extract_into + '/');
                }
                items_.push_back({.out = std::move(out), .inner = path, .entry = entry});
            });
            if (!found) {
                result_.errors.push_back(core::trf("{}: not in the archive", name));
            }
        }
        if (!request_.extract_into.empty()) {
            tops_.push_back({.name = request_.extract_into, .out = request_.extract_into});
        }
        // Folders first (shallow before deep), then files in the archive's order (a tar.gz is
        // inflated once), then links (a hard link needs its file out first).
        const auto rank = [](const Item& item) {
            if (item.entry == nullptr || item.entry->type == archive::Type::directory) {
                return 0;
            }
            if (item.entry->type == archive::Type::file) {
                return 1;
            }
            return 2;
        };
        std::ranges::sort(items_, [&](const Item& a, const Item& b) {
            const int ra = rank(a);
            const int rb = rank(b);
            if (ra != rb) {
                return ra < rb;
            }
            if (ra == 0) {
                return std::ranges::count(a.out, '/') < std::ranges::count(b.out, '/') ||
                       (std::ranges::count(a.out, '/') == std::ranges::count(b.out, '/') &&
                        a.out < b.out);
            }
            if (ra == 1 && a.entry->locator != b.entry->locator) {
                return a.entry->locator < b.entry->locator;
            }
            return a.out < b.out;
        });
        for (const Item& item : items_) {
            if (item.entry != nullptr && item.entry->type == archive::Type::file &&
                item.entry->unreadable == archive::Unreadable::none) {
                progress_.bytes_total = saturating_add(progress_.bytes_total, item.entry->size);
                ++progress_.files_total;
            }
        }
    }

    // The names of the archive's folder that change on this disk.
    const NewNames& new_names(const std::string& folder) {
        static const NewNames kNone;
        const std::vector<Entry>* const entries = tree_->folder(folder);
        if (entries == nullptr) {
            return kNone;
        }
        const auto [it, added] = new_names_.try_emplace(folder);
        if (added) {
            const bool top = join(folder, "") == prefix_;  // where the items asked for are
            std::unordered_set<std::string_view> asked;
            if (top) {
                asked.insert(request_.names.begin(), request_.names.end());
            }
            std::vector<std::string> names;
            std::vector<std::string> others;
            for (const Entry& entry : *entries) {
                (top && !asked.contains(entry.name) ? others : names).push_back(entry.name);
            }
            it->second =
                fitting_names(std::move(names), std::move(others), [&](const std::string& name) {
                    return tree_->folder(join(folder, name)) != nullptr;
                });
        }
        return it->second;
    }

    std::string new_name(const std::string& folder, const std::string& name) {
        const NewNames& changed = new_names(folder);
        const auto it = changed.find(name);
        return it == changed.end() ? name : it->second;
    }

    // Every path to make, with the names this disk accepts.
    void fit_names() {
        const std::string into = fitting(request_.extract_into);
        const auto fit = [&](const std::string& inner) {
            std::string out = into;
            std::size_t start = prefix_.size();
            while (start < inner.size()) {
                const std::size_t slash = std::min(inner.find('/', start), inner.size());
                out = join(out, new_name(inner.substr(0, start == 0 ? 0 : start - 1),
                                         inner.substr(start, slash - start)));
                start = slash + 1;
            }
            return out;
        };
        for (Item& item : items_) {
            item.out = fit(item.inner);
        }
        if (!into.empty()) {
            tops_.front().out = into;
            return;
        }
        for (Top& top : tops_) {
            top.out = fit(prefix_ + top.out);
        }
    }

    // The archive's folder that part leads to from folder, links followed; nullopt when none.
    std::optional<std::string> enter(std::string folder, std::string_view part) {
        std::vector<std::string_view> ahead{part};  // the next one last
        int links = 0;
        while (!ahead.empty()) {
            if (++parts_walked_ > kMostParts) {
                return std::nullopt;
            }
            const std::string_view next = ahead.back();
            ahead.pop_back();
            if (next.empty() || next == ".") {
                continue;
            }
            if (next == "..") {
                if (folder.empty()) {
                    return std::nullopt;
                }
                folder = split(folder).first;
                continue;
            }
            std::string path = join(folder, next);
            if (tree_->folder(path) != nullptr) {
                folder = std::move(path);
                continue;
            }
            const archive::Entry* const entry = tree_->entry(path);
            if (entry == nullptr || entry->type != archive::Type::symlink ||
                entry->link.starts_with('/') || ++links > kMostLinks) {
                return std::nullopt;
            }
            std::string_view rest = entry->link;
            while (!rest.empty()) {  // from its end: the first part comes next
                const std::size_t slash = rest.rfind('/');
                const std::size_t start = slash == std::string_view::npos ? 0 : slash + 1;
                ahead.push_back(rest.substr(start));
                rest = rest.substr(0, start == 0 ? 0 : slash);
                ++parts_walked_;
            }
        }
        return folder;
    }

    // A symbolic link's target with the names on this disk. ".." never changes.
    std::string new_target(const Item& item) {
        const std::string& target = item.entry->link;
        std::string out;
        std::optional<std::string> folder = split(item.inner).first;
        std::size_t start = 0;
        while (folder && start < target.size()) {
            const std::size_t slash = std::min(target.find('/', start), target.size());
            const std::string part = target.substr(start, slash - start);
            out += new_name(*folder, part);
            if (slash < target.size()) {
                out += '/';
                folder = enter(std::move(*folder), part);
            }
            start = slash + 1;
        }
        return start < target.size() ? out + target.substr(start) : out;
    }

    // The free space, and an archive that unpacks to far more than it weighs.
    bool check(const std::filesystem::path& archive) {
        struct statvfs space{};
        if (::statvfs(request_.destination.c_str(), &space) == 0) {
            result_.refused =
                space_refusal({.blocks = static_cast<std::uint64_t>(space.f_blocks),
                               .available = static_cast<std::uint64_t>(space.f_bavail),
                               .fragment_size = static_cast<std::uint64_t>(space.f_frsize)},
                              progress_.bytes_total);
            if (!result_.refused.empty()) {
                return false;
            }
        }
        std::error_code error;
        const std::uintmax_t packed = std::filesystem::file_size(archive, error);
        if (!error && progress_.bytes_total > kAskAbove &&
            progress_.bytes_total / std::max<std::uint64_t>(packed, 1) > kAskRatio) {
            Conflict question;
            question.name = archive.filename().string();
            question.destination = request_.destination;
            question.question = core::trf(
                "It unpacks to {} from {}: {} times its size.", human_size(progress_.bytes_total),
                human_size(packed), progress_.bytes_total / std::max<std::uint64_t>(packed, 1));
            if (!callbacks_.resolve || callbacks_.resolve(question) != Resolution::replace) {
                result_.cancelled = true;
                return false;
            }
        }
        return true;
    }

    bool make_staging() {
        std::random_device random;
        for (int attempt = 0; attempt < 16; ++attempt) {
            std::string name = std::format("{}{:08x}", kStaging, random());
            if (::mkdirat(destination_.get(), name.c_str(), 0700) == 0) {
                staging_ =
                    Fd{open_beneath(destination_.get(), name.c_str(), O_RDONLY | O_DIRECTORY)};
                if (staging_.get() < 0) {
                    result_.refused = errno_text(errno);
                    ::unlinkat(destination_.get(), name.c_str(), AT_REMOVEDIR);
                    return false;
                }
                staging_name_ = std::move(name);
                return true;
            }
            if (errno != EEXIST) {
                result_.refused =
                    std::format("{}: {}", request_.destination.string(), errno_text(errno));
                return false;
            }
        }
        result_.refused = core::tr("No free name for the extraction's folder");
        return false;
    }

    // The item for people to read, by its names in the archive.
    std::string label(const Item& item) const {
        return windows_names_ ? join(request_.extract_into, item.inner.substr(prefix_.size()))
                              : item.out;
    }

    void fail(const Item& item, std::string_view why) {
        result_.errors.push_back(std::format("{}: {}", label(item), why));
    }

    void extract(const std::filesystem::path& archive) {
        Folders folders{staging_.get()};
        // Shift+Esc stops an entry being written, however large: the engine is stopped with it.
        std::unique_ptr<archive::EntrySequence> sequence = archive::open_entry_sequence(
            archive, tree_->format(), [this] { return transfer_stopped(token_, callbacks_); });
        std::unordered_map<std::string, std::string> made;  // inner path -> out path, files
        std::vector<const Item*> folder_items;
        std::vector<const Item*> links;
        std::vector<const Item*> written;
        for (const Item& item : items_) {
            if (transfer_stopped(token_, callbacks_)) {
                return;
            }
            const archive::Entry* entry = item.entry;
            if (entry == nullptr || entry->type == archive::Type::directory) {
                if (folders.open(item.out) < 0) {
                    fail(item, errno_text(errno));
                } else if (entry != nullptr) {
                    folder_items.push_back(&item);
                }
                continue;
            }
            if (entry->type != archive::Type::file && sequence) {
                // Every file is written (they come before the links): the engine goes first.
                sequence.reset();
                drop_files_changed(folders, written, made);
            }
            const auto [parent, name] = split(item.out);
            const int dir = folders.open(parent);
            if (dir < 0) {
                fail(item, errno_text(errno));
                continue;
            }
            switch (entry->type) {
                case archive::Type::file:
                    if (write_file(item, dir, name, *sequence)) {
                        made.emplace(item.inner, item.out);
                        written.push_back(&item);
                    }
                    break;
                case archive::Type::symlink: {
                    const std::string target = windows_names_ ? new_target(item) : entry->link;
                    if (!link_stays_inside(item.out, target)) {
                        fail(item, core::tr("a link leading outside, left out"));
                    } else if (::symlinkat(target.c_str(), dir, name.c_str()) != 0) {
                        fail(item, errno_text(errno));
                    } else {
                        links.push_back(&item);
                    }
                    break;
                }
                case archive::Type::hardlink: {
                    const std::optional<std::string> target = clean_inner_path(entry->link);
                    const auto it = target ? made.find(*target) : made.end();
                    if (it == made.end()) {
                        fail(item, core::tr("a link to a file not extracted, left out"));
                        break;
                    }
                    const auto [target_parent, target_name] = split(it->second);
                    const Fd from{::dup(folders.open(target_parent))};
                    const int to = folders.open(parent);
                    if (from.get() < 0 || to < 0 ||
                        ::linkat(from.get(), target_name.c_str(), to, name.c_str(), 0) != 0) {
                        fail(item, errno_text(errno));
                    }
                    break;
                }
                case archive::Type::other:
                case archive::Type::directory:
                    fail(item, core::tr("not a file, left out"));
                    break;
            }
        }
        if (sequence) {  // nothing but files
            sequence.reset();
            drop_files_changed(folders, written, made);
        }
        // Before the folders' times: removing a link changes its folder's.
        drop_links_not_inside(folders, links);
        // The folders' permissions and times last, deepest first: writing inside changes them.
        for (const Item* const each : std::views::reverse(folder_items)) {
            const Item& item = *each;
            const Fd dir{open_beneath(staging_.get(), item.out.c_str(), O_RDONLY | O_DIRECTORY)};
            if (dir.get() >= 0) {
                ::fchmod(dir.get(), folder_mode(item.entry->mode));
                if (item.entry->mtime != 0) {
                    const std::array<timespec, 2> times = times_of(item.entry->mtime);
                    ::futimens(dir.get(), times.data());
                }
            }
        }
    }

    // The links made, looked at once all of them are there: each is followed by the kernel
    // beneath its top ("s -> ." and then "s/s/../.." climb above it, which the text check cannot
    // see). One that leads outside, or to nothing extracted (where it leads later cannot be
    // told), is removed. All are looked at before any goes: one that passes through a link
    // leading outside leads outside too.
    void drop_links_not_inside(Folders& folders, const std::vector<const Item*>& links) {
        std::vector<std::pair<const Item*, int>> dropped;
        for (const Item* const item : links) {
            const std::size_t slash = item->out.find('/');
            Fd top;
            int root = staging_.get();
            std::string rest = item->out;
            if (slash != std::string::npos) {
                top = Fd{open_beneath(staging_.get(), item->out.substr(0, slash).c_str(),
                                      O_RDONLY | O_DIRECTORY)};
                root = top.get();
                rest = item->out.substr(slash + 1);
            }
            const Fd resolved{root < 0 ? -1 : resolve_beneath(root, rest.c_str())};
            if (resolved.get() < 0) {
                dropped.emplace_back(item, errno);
            }
        }
        for (const auto& [item, error] : dropped) {
            const auto [parent, name] = split(item->out);
            const int dir = folders.open(parent);
            if (dir < 0 || ::unlinkat(dir, name.c_str(), 0) != 0) {
                fail(*item, errno_text(errno));
            } else {
                fail(*item, error == EXDEV ? core::tr("a link leading outside, left out")
                                           : core::tr("a link to nothing extracted, left out"));
            }
        }
    }

    // The files written, looked at again once the engine that wrote them is gone: it was given
    // each file's descriptor and could keep a copy, to write after its answer was checked. One
    // that is no longer its entry's size is removed.
    void drop_files_changed(Folders& folders, const std::vector<const Item*>& written,
                            std::unordered_map<std::string, std::string>& made) {
        for (const Item* const item : written) {
            const auto [parent, name] = split(item->out);
            const int dir = folders.open(parent);
            struct stat info{};
            if (dir >= 0 && ::fstatat(dir, name.c_str(), &info, AT_SYMLINK_NOFOLLOW) == 0 &&
                S_ISREG(info.st_mode) && std::cmp_equal(info.st_size, item->entry->size)) {
                continue;
            }
            if (dir >= 0) {
                ::unlinkat(dir, name.c_str(), 0);
            }
            made.erase(item->inner);
            result_.bytes_done =
                result_.bytes_done > item->entry->size ? result_.bytes_done - item->entry->size : 0;
            --result_.files_done;
            progress_.bytes_done = progress_.bytes_done > item->entry->size
                                       ? progress_.bytes_done - item->entry->size
                                       : 0;
            --progress_.files_done;
            fail(*item, core::tr("not the size the archive says, left out"));
        }
        if (callbacks_.progress) {
            callbacks_.progress(progress_);
        }
    }

    bool write_file(const Item& item, int dir, const std::string& name,
                    archive::EntrySequence& sequence) {
        const archive::Entry& entry = *item.entry;
        if (entry.unreadable == archive::Unreadable::encrypted) {
            fail(item, core::tr("encrypted, left out"));
            return false;
        }
        if (entry.unreadable != archive::Unreadable::none) {
            fail(item, core::tr("compressed in a way not read yet, left out"));
            return false;
        }
        progress_.current = label(item);
        if (callbacks_.progress) {
            callbacks_.progress(progress_);
        }
        std::string target = name;
        Fd file;
        if (copies_only_) {
            // On gvfs/MTP, write to a temporary name so rename flushes the stream or fails.
            for (int attempt = 0; attempt < kMostNames; ++attempt) {
                target = std::format(".nordend-part-{}-{}", ::getpid(), ++temporaries_);
                file = Fd{open_beneath(dir, target.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600)};
                if (file.get() >= 0 || errno != EEXIST) {
                    break;
                }
            }
        } else {
            file = Fd{open_beneath(dir, target.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600)};
        }
        if (file.get() < 0) {
            fail(item, errno_text(errno));
            return false;
        }
        // Never more than the archive says: an entry that holds more is refused by the engine.
        const archive::Read read = sequence.read(entry, file.get(), entry.size);
        if (read.failure != archive::Failure::none || read.bytes != entry.size) {
            ::unlinkat(dir, target.c_str(), 0);
            fail(item, read.detail.empty() ? std::string_view{core::tr("it could not be read")}
                                           : std::string_view{core::tr(read.detail.c_str())});
            return false;
        }
        // The file as it is, not only the count the engine gave: it may write more, or grow it.
        if (!has_size(file.get(), entry.size)) {
            ::unlinkat(dir, target.c_str(), 0);
            fail(item, core::tr("not the size the archive says, left out"));
            return false;
        }
        mode_t mode = file_mode(entry.mode);
        // Where the mark cannot be written, the program loses its execute bits instead, which
        // asks all the same.
        if ((mode & kAnyExecute) != 0 && !set_origin(file.get(), origin_)) {
            mode &= ~kAnyExecute;
        }
        ::fchmod(file.get(), mode);
        if (entry.mtime != 0) {
            const std::array<timespec, 2> times = times_of(entry.mtime);
            ::futimens(file.get(), times.data());
        }
        if (file.close_now() != 0) {
            const int error = errno;
            ::unlinkat(dir, target.c_str(), 0);
            fail(item, errno_text(error));
            return false;
        }
        if (copies_only_) {
            if (const std::error_code placed =
                    place_new_at(dir, target.c_str(), dir, name.c_str())) {
                ::unlinkat(dir, target.c_str(), 0);
                fail(item, errno_text(placed.value()));
                return false;
            }
            if (const VerifiedWrite check = verify_written_file(dir, name.c_str(), entry.size);
                check.error) {
                fail(item, check.problem);
                return false;
            }
        }
        progress_.bytes_done = saturating_add(progress_.bytes_done, read.bytes);
        ++progress_.files_done;
        result_.bytes_done = saturating_add(result_.bytes_done, read.bytes);
        ++result_.files_done;
        if (callbacks_.progress) {
            callbacks_.progress(progress_);
        }
        return true;
    }

    // The names changed among what was made.
    std::size_t count_renamed() const {
        const auto renamed = [this](const Item& item) {
            struct stat info{};
            return split(item.out).second != split(item.inner).second &&
                   ::fstatat(staging_.get(), item.out.c_str(), &info, AT_SYMLINK_NOFOLLOW) == 0;
        };
        const bool into = !request_.extract_into.empty() && tops_.front().out != tops_.front().name;
        return static_cast<std::size_t>(std::ranges::count_if(items_, renamed)) + (into ? 1 : 0);
    }

    // Each item made, renamed into the destination under its name or the first free "x 2";
    // never over anything.
    void publish() {
        const std::size_t renamed = windows_names_ ? count_renamed() : 0;

        struct Ready {
            const Top* top{nullptr};
            bool folder{false};
            bool regular{false};
        };

        std::vector<Ready> ready;
        ready.reserve(tops_.size());
        bool any_regular = false;
        for (const Top& top : tops_) {
            struct stat info{};
            if (::fstatat(staging_.get(), top.out.c_str(), &info, AT_SYMLINK_NOFOLLOW) != 0) {
                if (errno != ENOENT) {  // else nothing of it could be extracted: told already
                    result_.errors.push_back(std::format("{}: {}", top.name, errno_text(errno)));
                }
                continue;
            }
            const bool regular = S_ISREG(info.st_mode);
            any_regular = any_regular || regular;
            ready.push_back({.top = &top, .folder = S_ISDIR(info.st_mode), .regular = regular});
        }
        // The sidecars there before anything is placed (TransferResult::strangers).
        std::error_code unread;
        std::vector<std::string> there_before;
        if (any_regular) {
            there_before = names_in(request_.destination, unread);
            if (unread) {
                there_before.clear();
            }
        }
        const SidecarIndex sidecars_before{there_before};
        for (const Ready& item : ready) {
            const Top& top = *item.top;
            std::string name = top.out;
            bool placed = false;
            for (int attempt = 0; attempt < kMostNames && !placed; ++attempt) {
                if (attempt > 0) {
                    name = free_name(request_.destination, top.out, item.folder, {});
                }
                const std::error_code error =
                    place_new_at(staging_.get(), top.out.c_str(), destination_.get(), name.c_str());
                if (!error) {
                    placed = true;
                } else if (error != std::errc::file_exists) {
                    result_.errors.push_back(
                        std::format("{}: {}", top.name, errno_text(error.value())));
                    break;
                }
            }
            if (placed) {
                result_.placed.push_back(name);
                // From where a copy would take it again (Ctrl+Shift+Z): the archive's folder.
                result_.items.push_back({.from = request_.extract_into.empty()
                                                     ? request_.source / top.name
                                                     : request_.source,
                                         .to = request_.destination / name});
                if (item.regular) {
                    if (unread) {
                        result_.no_undo = true;
                    } else {
                        for (const std::string& sidecar : sidecars_before.of(name)) {
                            result_.strangers.push_back(request_.destination / sidecar);
                        }
                    }
                }
            }
        }
        result_.renamed = result_.placed.empty() ? 0 : renamed;
    }

    const TransferRequest& request_;
    const core::CancelToken& token_;
    const TransferCallbacks& callbacks_;
    std::shared_ptr<const ArchiveTree> tree_;
    std::vector<Item> items_;
    std::vector<Top> tops_;
    std::string prefix_;         // of every Item::inner: the source folder and '/'
    bool windows_names_{false};  // extracted to FAT, exFAT or NTFS (windows_names)
    bool copies_only_{false};    // extracted to gvfs, kio-fuse or MTP (takes_copies_only)
    std::uint64_t temporaries_{0};
    std::unordered_map<std::string, NewNames> new_names_;  // by the archive's folder
    std::size_t parts_walked_{0};                          // of link targets (kMostParts)
    TransferProgress progress_;
    TransferResult result_;
    Fd destination_;
    Fd staging_;
    std::string staging_name_;
    std::string origin_;  // what a program extracted carries in user.xdg.origin.url
};

constexpr const char* kOpenedMark = ".nordend-opened";  // a line of file_mark() for each file

// The same until a file is written to or replaced; allowing it to run does not count.
std::string file_mark(const struct stat& info) {
    return std::format("{} {} {}.{:09}\n", info.st_ino, info.st_size, info.st_mtim.tv_sec,
                       info.st_mtim.tv_nsec);
}

// Removes what an interrupted extraction left in a folder of extract_to_open. Nothing in it was
// opened yet.
void remove_unfinished(const std::filesystem::path& folder) {
    std::vector<std::filesystem::path> unfinished;
    std::error_code error;
    for (std::filesystem::directory_iterator it{folder, error}, end; !error && it != end;
         it.increment(error)) {
        if (!it->path().filename().string().starts_with(kStaging)) {
            return;
        }
        unfinished.push_back(it->path());
    }
    if (error) {
        return;
    }
    for (const std::filesystem::path& staging : unfinished) {
        std::filesystem::remove_all(staging, error);
    }
    ::rmdir(folder.c_str());
}

// Removes a folder of extract_to_open if it holds nothing but the files its mark tells of:
// anything else is somebody's work.
void remove_opened(const std::filesystem::path& folder) {
    const std::filesystem::path mark = folder / kOpenedMark;
    const core::TextFile marked = core::read_text_file(mark, std::size_t{1} << 20U);
    if (marked.status == core::TextFileStatus::missing) {
        remove_unfinished(folder);
        return;
    }
    if (marked.status != core::TextFileStatus::ok) {
        return;
    }
    std::unordered_set<std::string> known;
    for (std::string_view left = marked.text; !left.empty();) {
        const std::size_t end = std::min(left.find('\n'), left.size() - 1) + 1;
        known.emplace(left.substr(0, end));
        left.remove_prefix(end);
    }
    std::vector<std::filesystem::path> files;
    std::error_code error;
    for (std::filesystem::directory_iterator it{folder, error}, end; !error && it != end;
         it.increment(error)) {
        if (it->path() == mark) {
            continue;
        }
        struct stat info{};
        if (::lstat(it->path().c_str(), &info) != 0 || S_ISDIR(info.st_mode) ||
            !known.contains(file_mark(info))) {
            return;
        }
        files.push_back(it->path());
    }
    if (error) {
        return;
    }
    for (const std::filesystem::path& file : files) {
        ::unlink(file.c_str());
    }
    ::unlink(mark.c_str());
    ::rmdir(folder.c_str());
}

}  // namespace

TransferResult run_extract(const TransferRequest& request, const core::CancelToken& token,
                           const TransferCallbacks& callbacks) {
    return Extractor{request, token, callbacks}.run();
}

std::filesystem::path opened_files_folder() {
    const char* cache = std::getenv("XDG_CACHE_HOME");  // NOLINT(concurrency-mt-unsafe): read only
    std::filesystem::path base;
    if (cache != nullptr && *cache == '/') {
        base = cache;
    } else if (const char* home = std::getenv("HOME");  // NOLINT(concurrency-mt-unsafe)
               home != nullptr && *home == '/') {
        base = std::filesystem::path{home} / ".cache";
    } else {
        return {};
    }
    return base / "nordend" / "opened";
}

ExtractedToOpen extract_to_open(const std::filesystem::path& source,
                                const std::vector<std::string>& names,
                                const core::CancelToken& token) {
    ExtractedToOpen out;
    const std::filesystem::path base = opened_files_folder();
    std::error_code error;
    if (base.empty() || (std::filesystem::create_directories(base, error), error)) {
        out.result.refused =
            core::trf("No folder to extract into: {}",
                      base.empty() ? std::string{core::tr("HOME is not set")} : error.message());
        return out;
    }
    ::chmod(base.c_str(), 0700);
    // Yesterday's: gone (a program still holding one keeps reading it).
    const auto day_ago = std::filesystem::file_time_type::clock::now() - std::chrono::hours{24};
    for (std::filesystem::directory_iterator it{base, error}, end; !error && it != end;
         it.increment(error)) {
        std::error_code ignored;
        if (std::filesystem::last_write_time(it->path(), ignored) < day_ago && !ignored) {
            remove_opened(it->path());
        }
    }
    std::string pattern = (base / "XXXXXX").string();
    if (::mkdtemp(pattern.data()) == nullptr) {
        out.result.refused = core::trf("No folder to extract into: {}", errno_text(errno));
        return out;
    }
    out.folder = pattern;
    TransferCallbacks callbacks;
    callbacks.resolve = [](const Conflict& /*conflict*/) { return Resolution::cancel; };
    out.result = run_extract({.kind = TransferKind::copy,
                              .source = source,
                              .names = names,
                              .destination = out.folder,
                              .force_copy = false},
                             token, callbacks);
    if (out.result.cancelled && out.result.placed.empty() && !token.cancelled()) {
        out.result.refused = core::tr("It unpacks to far more than the archive weighs: not opened");
    }
    // Read-only: a change saved here would not reach the archive.
    constexpr std::filesystem::perms writable = std::filesystem::perms::owner_write |
                                                std::filesystem::perms::group_write |
                                                std::filesystem::perms::others_write;
    std::string mark;
    for (const PlacedItem& item : out.result.items) {
        std::error_code ignored;
        std::filesystem::permissions(
            item.to, writable,
            std::filesystem::perm_options::remove | std::filesystem::perm_options::nofollow,
            ignored);
        struct stat info{};
        if (::lstat(item.to.c_str(), &info) == 0) {
            mark += file_mark(info);
        }
    }
    std::ofstream marked{out.folder / kOpenedMark, std::ios::binary | std::ios::noreplace};
    if (!(marked << mark).flush()) {  // without it the folder would never be removed
        out.result.refused = std::format("{}: {}", out.folder.string(), errno_text(errno));
        std::error_code ignored;
        std::filesystem::remove_all(out.folder, ignored);
    }
    return out;
}

}  // namespace nordend::fs
