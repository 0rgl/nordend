#include "nordend/fs/links.hpp"

#include <cerrno>
#include <fcntl.h>
#include <format>
#include <functional>
#include <optional>
#include <string>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>
#include <utility>
#include <vector>

#include "dir_pins.hpp"
#include "names.hpp"
#include "nordend/core/i18n.hpp"
#include "nordend/fs/measure.hpp"
#include "nordend/fs/operations.hpp"
#include "nordend/fs/places.hpp"
#include "replaced.hpp"

namespace nordend::fs {
namespace {

constexpr std::string_view kTemporary = ".nordend-part-";  // as a copy's
constexpr int kTries = 10'000;                             // numbers tried, as make_folder()
constexpr int kMaxLinkSteps = 40;                          // as the kernel's SYMLOOP_MAX

std::error_code last_error() { return {errno, std::generic_category()}; }

// A file descriptor closed on every path.
class Fd {
public:
    explicit Fd(int fd) : fd_{fd} {}

    ~Fd() {
        if (fd_ >= 0) {
            close(fd_);
        }
    }

    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    Fd(Fd&&) = delete;
    Fd& operator=(Fd&&) = delete;

    [[nodiscard]] int get() const noexcept { return fd_; }

private:
    int fd_;
};

// The real path of the open folder, as /proc/self/fd says it: the folder the links go into, not
// whatever its path names by now. canonical() when /proc is not mounted.
std::filesystem::path real_path_of(int folder, const std::filesystem::path& path) {
    std::error_code error;
    std::filesystem::path real =
        std::filesystem::read_symlink(std::format("/proc/self/fd/{}", folder), error);
    if (error || !real.is_absolute()) {
        real = std::filesystem::canonical(path, error);
    }
    return error ? std::filesystem::path{} : real;
}

// A link holding contents, made in folder under name's link names from number up: the first one
// free. Its name; empty, and error set, when none could be made.
std::string make_free(int folder, const std::filesystem::path& contents, std::string_view name,
                      bool directory, bool own_folder, int number, std::error_code& error) {
    for (; number <= kTries; ++number) {
        std::string candidate = link_name(name, directory, own_folder, number);
        if (symlinkat(contents.c_str(), folder, candidate.c_str()) == 0) {
            return candidate;
        }
        if (errno != EEXIST) {
            error = last_error();
            return {};
        }
    }
    error = std::make_error_code(std::errc::file_exists);
    return {};
}

// A link holding contents put in place of name in folder: made under a hidden name first, then
// put in the place of the old entry, so name is never missing. Nothing is left behind on failure.
// keep: how the old entry goes to the trash, if it does.
std::error_code replace_with_link(
    int folder, const std::filesystem::path& contents, const std::string& name,
    const std::function<std::error_code(const std::string& temporary)>& keep) {
    std::string temporary;
    for (int number = 1;; ++number) {
        if (number > kTries) {
            return std::make_error_code(std::errc::file_exists);
        }
        temporary = std::format("{}{}-{}", kTemporary, getpid(), number);
        if (symlinkat(contents.c_str(), folder, temporary.c_str()) == 0) {
            break;
        }
        if (errno != EEXIST) {
            return last_error();
        }
    }
    std::error_code error;
    if (keep) {
        error = keep(temporary);
    } else if (renameat(folder, temporary.c_str(), folder, name.c_str()) != 0) {
        error = last_error();
    }
    if (error) {
        unlinkat(folder, temporary.c_str(), 0);
    }
    return error;
}

// Follows path (from start when relative) as the kernel would; true if any step is the entry
// target_name in target_folder. steps: the links already followed.
bool path_passes(const std::filesystem::path& start, const std::filesystem::path& path, int steps,
                 const struct stat& target_folder, std::string_view target_name,
                 const struct stat* target_entry) {
    constexpr std::size_t kMaxPending = 4096;
    const auto push_parts = [](std::vector<std::string>& pending, const std::filesystem::path& p) {
        std::vector<std::string> parts;
        for (const std::filesystem::path& part : p) {
            const std::string text = part.string();
            if (!text.empty() && text != "/") {
                parts.push_back(text);
            }
        }
        if (pending.size() + parts.size() > kMaxPending) {
            return false;
        }
        for (auto it = parts.rbegin(); it != parts.rend(); ++it) {
            pending.push_back(std::move(*it));
        }
        return true;
    };

    std::filesystem::path cur = path.is_absolute() ? std::filesystem::path{"/"} : start;
    std::vector<std::string> pending;
    if (!push_parts(pending, path)) {
        return false;
    }
    std::error_code error;
    while (!pending.empty()) {
        const std::string part = std::move(pending.back());
        pending.pop_back();
        if (part.empty() || part == ".") {
            continue;
        }
        if (part == "..") {
            cur = cur.parent_path();
            continue;
        }
        const std::filesystem::path parent = cur;
        cur /= part;
        struct stat info{};
        if (lstat(cur.c_str(), &info) != 0) {
            return false;
        }
        const bool same_name = part == target_name;
        const bool same_entry = target_entry != nullptr && info.st_dev == target_entry->st_dev &&
                                info.st_ino == target_entry->st_ino &&
                                (info.st_nlink == 1 || only_case_differs(part, target_name));
        if (same_name || same_entry) {
            struct stat dir_info{};
            if (stat(parent.c_str(), &dir_info) == 0 && dir_info.st_dev == target_folder.st_dev &&
                dir_info.st_ino == target_folder.st_ino) {
                return true;
            }
        }
        if (S_ISLNK(info.st_mode)) {
            if (++steps > kMaxLinkSteps) {
                return false;
            }
            error.clear();
            const std::filesystem::path raw = std::filesystem::read_symlink(cur, error);
            if (error || raw.empty()) {
                return false;
            }
            cur = raw.is_absolute() ? std::filesystem::path{"/"} : parent;
            if (!push_parts(pending, raw)) {
                return false;
            }
        }
    }
    return false;
}

}  // namespace

bool link_leads_to(const std::filesystem::path& link, const std::filesystem::path& base_dir,
                   const struct stat& target_folder, std::string_view target_name,
                   const struct stat* target_entry) {
    std::error_code error;
    const std::filesystem::path first = std::filesystem::read_symlink(link, error);
    if (error || first.empty()) {
        return false;
    }
    std::filesystem::path start;
    if (first.is_absolute()) {
        start = "/";
    } else {
        const std::filesystem::path origin =
            base_dir.empty() ? std::filesystem::path{"."} : base_dir;
        const std::filesystem::path dir = std::filesystem::canonical(origin, error);
        start = error ? origin : dir;
    }
    return path_passes(start, first, 1, target_folder, target_name, target_entry);
}

std::optional<LinkTarget> link_target(const std::filesystem::path& link) {
    std::error_code error;
    const std::filesystem::path contents = std::filesystem::read_symlink(link, error);
    if (error || contents.empty()) {
        return std::nullopt;
    }
    std::filesystem::path path = link.parent_path() / contents;
    while (path.has_relative_path() && !path.has_filename()) {
        path = path.parent_path();  // "sub" from "../sub/"
    }
    LinkTarget target{.path = path.lexically_normal(), .contents = contents.string()};
    const std::filesystem::file_type type = std::filesystem::symlink_status(path, error).type();
    if (type == std::filesystem::file_type::none) {
        target.state = LinkTarget::State::unreachable;
    } else if (type != std::filesystem::file_type::not_found) {
        target.state = LinkTarget::State::there;
    }
    if (target.state == LinkTarget::State::there &&
        std::ranges::find(path, std::filesystem::path{".."}) != path.end()) {
        // ".." after a linked folder climbs from where that folder leads, as the kernel reads it.
        std::filesystem::path name = path.filename();
        std::filesystem::path folder = path.parent_path();
        if (name == "." || name == "..") {
            folder = std::move(path);
            name.clear();
        }
        std::filesystem::path real = std::filesystem::weakly_canonical(folder, error);
        if (!error) {
            target.path = name.empty() ? std::move(real) : real / name;
        }
    }
    return target;
}

bool same_tree(const std::filesystem::path& link_folder, const std::filesystem::path& item_folder,
               bool same_device) {
    if (!same_device || !link_folder.is_absolute() || !item_folder.is_absolute()) {
        return false;
    }
    const std::filesystem::path link_below = link_folder.relative_path();
    const std::filesystem::path item_below = item_folder.relative_path();
    return !link_below.empty() && !item_below.empty() && *link_below.begin() == *item_below.begin();
}

std::filesystem::path link_contents(const std::filesystem::path& item,
                                    const std::filesystem::path& link_folder) {
    std::filesystem::path relative = item.lexically_relative(link_folder);
    return relative.empty() ? item : relative;
}

std::string link_name(std::string_view name, bool folder, bool own_folder, int number) {
    // TRANSLATORS: The name of a link made in the folder of its file; {} is that file's name.
    std::string base =
        own_folder ? default_name(core::trf("Link to {}", name), std::format("Link to {}", name))
                   : std::string{name};
    if (number <= 1) {
        return base;
    }
    const std::size_t start = folder ? name.size() : extension_start(name);
    const std::size_t at = base.size() - (name.size() - start);  // the item's extension
    return std::format("{} {}{}", base.substr(0, at), number, base.substr(at));
}

TransferResult run_link(const TransferRequest& request, const core::CancelToken& token,
                        const TransferCallbacks& callbacks) {
    TransferResult result;
    if (const std::optional<FstabMount> missing =
            missing_mount(request.fstab, request.destination)) {
        result.refused = unmounted_text(*missing);
        return result;
    }
    if (is_phone_path(read_proc_file(request.mount_table), request.destination)) {
        result.refused = phone_read_only_text();
        return result;
    }
    // The folder chosen is followed as a copy follows it (a link to another disk); the links made
    // under it never are.
    const Fd folder{::open(request.destination.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC)};
    struct stat to{};
    if (folder.get() < 0 || fstat(folder.get(), &to) != 0) {
        result.refused =
            std::format("{}: {}", request.destination.string(), last_error().message());
        return result;
    }
    struct stat from{};
    const bool source_found = stat(request.source.c_str(), &from) == 0;
    const bool own_folder = source_found && from.st_dev == to.st_dev && from.st_ino == to.st_ino;

    // A relative target is worked out from the real paths: the kernel resolves it from where the
    // link really is (a ~/Pictures that is a link to another disk).
    std::filesystem::path real_source;
    std::filesystem::path real_destination;
    bool relative = false;
    if (source_found && !own_folder) {
        std::error_code ignored;
        real_source = std::filesystem::canonical(request.source, ignored);
        real_destination = real_path_of(folder.get(), request.destination);
        relative = !real_source.empty() && !real_destination.empty() &&
                   same_tree(real_destination, real_source, from.st_dev == to.st_dev);
    }

    DirPins pins;
    pins.pin(request.destination);
    pins.pin(request.source);
    pins.pin_entries(request.source, request.names);

    ReplacedFiles replaced_files{request.trash, request.trash_top, request.mount_table};
    const bool keeps = replaced_files.keeps(request.destination);

    TransferProgress progress;
    progress.files_total = request.names.size();
    const auto report = [&] {
        if (callbacks.progress) {
            callbacks.progress(progress);
        }
    };
    report();

    for (const std::string& name : request.names) {
        if (transfer_stopped(token, callbacks)) {
            result.cancelled = true;
            break;
        }
        progress.current = name;
        std::error_code ignored;
        const std::filesystem::path item =
            std::filesystem::absolute(request.source / name, ignored).lexically_normal();
        struct stat info{};
        if (lstat(item.c_str(), &info) != 0) {
            result.errors.push_back(std::format("{}: {}", name, last_error().message()));
            continue;
        }
        // A link to a folder is numbered as a folder is.
        struct stat followed{};
        const bool directory = S_ISDIR(info.st_mode) ||
                               (stat(item.c_str(), &followed) == 0 && S_ISDIR(followed.st_mode));
        const std::filesystem::path contents =
            relative ? link_contents(real_source / name, real_destination) : item;
        const std::string base = link_name(name, directory, own_folder);
        if (const std::optional<std::string> problem = name_problem(base)) {
            result.errors.push_back(std::format("{}: {}", name, *problem));
            continue;
        }

        struct stat there{};
        const bool taken = fstatat(folder.get(), base.c_str(), &there, AT_SYMLINK_NOFOLLOW) == 0;
        Resolution resolution = Resolution::keep_both;
        if (taken && !own_folder && !is_other_short_name(request.destination, base)) {
            resolution = callbacks.resolve
                             ? callbacks.resolve({.name = base,
                                                  .destination = request.destination,
                                                  .directory = false,
                                                  .target_directory = S_ISDIR(there.st_mode),
                                                  .merge = false,
                                                  .kept = keeps})
                             : Resolution::skip;
        }
        if (resolution == Resolution::cancel) {
            result.cancelled = true;
            break;
        }
        if (resolution == Resolution::skip) {
            continue;
        }

        std::string made;
        if (resolution == Resolution::replace) {
            struct stat current_there = there;
            const bool still_there =
                fstatat(folder.get(), base.c_str(), &current_there, AT_SYMLINK_NOFOLLOW) == 0;
            if (S_ISDIR(there.st_mode) || (still_there && S_ISDIR(current_there.st_mode))) {
                result.errors.push_back(
                    core::trf("{}: a folder has its name; a link does not replace a folder", base));
                continue;
            }
            const struct stat* const replaced = still_there ? &current_there : nullptr;
            // An absolute link is read through the item's own folders too.
            if (link_leads_to(item, item.parent_path(), to, base, replaced) ||
                (!relative && path_passes("/", item.parent_path(), 0, to, base, replaced))) {
                result.errors.push_back(
                    core::trf("{}: the link leads to what it would replace", base));
                continue;
            }
            std::vector<KeptFile> kept;  // empty when the old one left meanwhile
            const auto keep = [&](const std::string& temporary) -> std::error_code {
                std::expected<KeptFile, std::error_code> put =
                    replaced_files.put(request.destination / temporary, request.destination / base);
                if (!put) {
                    return put.error();
                }
                if (!put->trashed.empty()) {
                    put->from = item;
                    put->there = id_of(put->to);
                    kept.push_back(std::move(*put));
                }
                return {};
            };
            const std::error_code error = replace_with_link(
                folder.get(), contents, base,
                keeps ? keep : std::function<std::error_code(const std::string&)>{});
            if (error) {
                result.errors.push_back(std::format("{}: {}", base, error.message()));
                continue;
            }
            made = base;
            if (!keeps) {
                ++result.replaced;  // the old one is gone: an undo cannot bring it back
            } else if (kept.empty()) {
                result.items.push_back({.from = item, .to = request.destination / made});
            } else {
                add_kept(result, kept);
            }
        } else {
            // The name itself, or for Keep both the numbers from 2 up; a number taken meanwhile is
            // skipped.
            std::error_code error;
            made = make_free(folder.get(), contents, name, directory, own_folder, taken ? 2 : 1,
                             error);
            if (made.empty()) {
                result.errors.push_back(std::format("{}: {}", base, error.message()));
                continue;
            }
            result.items.push_back({.from = item, .to = request.destination / made});
        }
        result.placed.push_back(std::move(made));
        ++result.files_done;
        ++progress.files_done;
        report();
    }
    return result;
}

}  // namespace nordend::fs
