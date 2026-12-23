#include "nordend/fs/search.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <fcntl.h>
#include <fnmatch.h>
#include <limits>
#include <map>
#include <optional>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

#include "names.hpp"
#include "nordend/core/i18n.hpp"
#include "nordend/fs/directory.hpp"
#include "nordend/fs/places.hpp"
#include "nordend/fs/walk.hpp"

namespace nordend::fs {
namespace {

constexpr std::string_view kPrefix = "search:///?";

char lower(char c) noexcept {
    return c >= 'A' && c <= 'Z' ? static_cast<char>(c + ('a' - 'A')) : c;
}

std::string lowered(std::string_view text) {
    std::string out{text};
    std::ranges::transform(out, out.begin(), lower);
    return out;
}

// path's folder ("" at the top) and its last part.
std::pair<std::string_view, std::string_view> split(std::string_view path) {
    const std::size_t slash = path.rfind('/');
    if (slash == std::string_view::npos) {
        return {{}, path};
    }
    return {path.substr(0, slash), path.substr(slash + 1)};
}

bool has_hidden_part(std::string_view path) { return path.starts_with('.') || path.contains("/."); }

// Reads what matches, a folder's entries together.
class Collector {
public:
    Collector(const SearchPlace& place, const SearchOptions& options)
        : root_{place.root}, query_{place.query}, read_{.mime = options.mime} {}

    void add(std::string_view path) {
        const auto [folder, name] = split(path);
        if (folder != folder_ && !names_.empty()) {
            read();
        }
        folder_ = folder;
        names_.emplace_back(name);
    }

    [[nodiscard]] bool matches(std::string_view path) { return query_.matches(split(path).second); }

    std::vector<Entry> take() {
        if (!names_.empty()) {
            read();
        }
        return std::exchange(found_, {});
    }

private:
    void read() {
        for (std::optional<Entry>& entry : read_entries(root_ / folder_, names_, read_)) {
            if (!entry) {
                continue;  // gone meanwhile
            }
            if (!folder_.empty()) {
                entry->name.insert(0, folder_ + "/");
            }
            entry->is_hidden = entry->is_hidden || has_hidden_part(entry->name);
            found_.push_back(std::move(*entry));
        }
        names_.clear();
    }

    std::filesystem::path root_;
    NameQuery query_;
    ReadOptions read_;
    std::string folder_;
    std::vector<std::string> names_;  // in folder_, not read yet
    std::vector<Entry> found_;
};

WalkOptions everything(bool hidden) {
    return {.hidden = hidden, .max_entries = std::numeric_limits<std::size_t>::max()};
}

struct Descriptor {
    explicit Descriptor(int opened) : fd{opened} {}

    ~Descriptor() {
        if (fd >= 0) {
            ::close(fd);
        }
    }

    Descriptor(const Descriptor&) = delete;
    Descriptor& operator=(const Descriptor&) = delete;
    Descriptor(Descriptor&&) = delete;
    Descriptor& operator=(Descriptor&&) = delete;

    int fd;
};

std::vector<std::string> names_in(const std::filesystem::path& folder) {
    std::vector<std::string> names;
    std::error_code error;
    for (std::filesystem::directory_iterator at{folder, error}, end; !error && at != end;
         at.increment(error)) {
        names.push_back(at->path().filename().string());
    }
    return names;
}

enum class Reached : std::uint8_t { no, file, folder };

// What the walk would find at path: nothing past a link or on another disk.
Reached reached(const std::filesystem::path& root, std::string_view path) {
    struct stat top{};
    int folder = ::open(root.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (folder < 0 || ::fstat(folder, &top) != 0) {
        const Descriptor closed{folder};
        return Reached::no;
    }
    for (;;) {
        const Descriptor in{folder};
        const std::size_t slash = path.find('/');
        const std::string part{path.substr(0, slash)};
        struct stat info{};
        if (::fstatat(in.fd, part.c_str(), &info, AT_SYMLINK_NOFOLLOW) != 0) {
            return Reached::no;
        }
        const bool walked = S_ISDIR(info.st_mode) && info.st_dev == top.st_dev;
        if (slash == std::string_view::npos) {
            return walked ? Reached::folder : Reached::file;
        }
        if (!walked) {
            return Reached::no;
        }
        folder = ::openat(in.fd, part.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (folder < 0) {
            return Reached::no;
        }
        path.remove_prefix(slash + 1);
    }
}

}  // namespace

std::filesystem::path search_path(const std::filesystem::path& root, std::string_view query) {
    std::string path{kPrefix};
    for (const char c : query) {
        if (c == '/') {
            path += "%2F";
        } else if (c == '%') {
            path += "%25";
        } else {
            path += c;
        }
    }
    return {path + root.string()};
}

SearchPlace search_place(const std::filesystem::path& path) {
    if (!is_search(path)) {
        return {};
    }
    std::string_view rest = path.native();
    rest.remove_prefix(kPrefix.size());
    const std::size_t slash = rest.find('/');
    if (slash == std::string_view::npos) {
        return {};
    }
    SearchPlace place{.root = rest.substr(slash), .query = {}};
    for (std::size_t i = 0; i < slash; ++i) {
        if (rest.substr(i, 3) == "%2F" || rest.substr(i, 3) == "%25") {
            place.query += rest[i + 2] == 'F' ? '/' : '%';
            i += 2;
        } else {
            place.query += rest[i];
        }
    }
    return place;
}

bool is_search(const std::filesystem::path& path) { return path.native().starts_with(kPrefix); }

NameQuery::NameQuery(std::string_view query) {
    while (!query.empty()) {
        const std::size_t space = query.find(' ');
        const std::string_view word = query.substr(0, space);
        if (word.find_first_of("*?") != std::string_view::npos) {
            globs_.emplace_back(word);
        } else if (!word.empty()) {
            words_.push_back(lowered(word));
        }
        query.remove_prefix(space == std::string_view::npos ? query.size() : space + 1);
    }
}

bool NameQuery::matches(std::string_view name) {
    name_.assign(name);
    if (!std::ranges::all_of(globs_, [this](const std::string& glob) {
            return ::fnmatch(glob.c_str(), name_.c_str(), FNM_CASEFOLD) == 0;
        })) {
        return false;
    }
    std::ranges::transform(name_, name_.begin(), lower);
    return !empty() && std::ranges::all_of(words_, [this](const std::string& word) {
        return name_.contains(word);
    });
}

SearchResult search_folder(const SearchPlace& place, const SearchOptions& options,
                           const core::CancelToken& token,
                           const std::function<void(std::vector<Entry>)>& on_found) {
    SearchResult result;
    if (const Descriptor root{::open(place.root.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC)};
        root.fd < 0) {
        result.error = {errno, std::generic_category()};
        return result;
    }
    if (const std::optional<FstabMount> missing = missing_mount(options.fstab, place.root)) {
        result.error = std::make_error_code(std::errc::no_such_device);
        result.problem = core::trf("Nothing is mounted at {}: {} is not mounted",
                                   missing->point.string(), missing->source);
        return result;
    }
    Collector collector{place, options};
    std::size_t found = 0;
    const auto hand_over = [&] {
        if (std::vector<Entry> entries = collector.take(); !entries.empty()) {
            on_found(std::move(entries));
        }
    };
    walk(place.root, everything(options.hidden), token, [&](const PathBatch& batch) {
        for (std::size_t i = 0; i < batch.size() && !token.cancelled(); ++i) {
            if (!collector.matches(batch.path(i))) {
                continue;
            }
            if (found == options.limit) {
                result.truncated = true;
                break;
            }
            ++found;
            collector.add(batch.path(i));
        }
        hand_over();
        return !result.truncated;
    });
    return result;
}

ChangedPaths::ChangedPaths(std::vector<std::string> paths)
    : paths_{std::move(paths)}, all_(paths_.begin(), paths_.end()) {
    for (const std::string& path : paths_) {
        const auto [folder, name] = split(path);
        stems_.insert(path.substr(0, path.size() - split_last_extension(name).second.size()));
    }
}

bool ChangedPaths::covers(std::string_view path) const {
    for (std::string_view at = path; !at.empty(); at = split(at).first) {
        if (all_.contains(at)) {
            return true;
        }
    }
    if (!path.ends_with(".xmp")) {
        return false;
    }
    // "P1.ORF.xmp", "P1_01.ORF.xmp" or "P1.xmp".
    path.remove_suffix(4);
    if (stems_.contains(path)) {
        return true;
    }
    path.remove_suffix(split_last_extension(split(path).second).second.size());
    if (stems_.contains(path)) {
        return true;
    }
    const std::size_t number = path.find_last_not_of("0123456789");
    return number != std::string_view::npos && path[number] == '_' &&
           stems_.contains(path.substr(0, number));
}

FoundAgain search_again(const SearchPlace& place, const ChangedPaths& changed,
                        const SearchOptions& options, const core::CancelToken& token) {
    FoundAgain again;
    Collector collector{place, options};
    std::unordered_set<std::string> found;
    const auto add = [&](const std::string& path) {
        if (!collector.matches(path) || found.contains(path)) {
            return;
        }
        if (found.size() == options.limit) {
            again.truncated = true;
            return;
        }
        found.insert(path);
        collector.add(path);
    };
    std::map<std::string, std::unordered_set<std::string>, std::less<>> folders;
    for (const std::string& path : changed.paths()) {
        if (options.hidden || !has_hidden_part(path)) {
            const auto [folder, name] = split(path);
            folders[std::string{folder}].emplace(name);
        }
    }
    for (const auto& [folder, names] : folders) {
        if (token.cancelled() || again.truncated) {
            break;
        }
        if (!folder.empty() && reached(place.root, folder) != Reached::folder) {
            continue;
        }
        const std::string prefix = folder.empty() ? "" : folder + "/";
        // As the folder lists them: where case does not count, a file is found by its old name too.
        for (const std::string& name : names_in(place.root / folder)) {
            const std::string path = prefix + name;
            if (!names.contains(name)) {
                if (name.ends_with(".xmp") && (options.hidden || !name.starts_with('.')) &&
                    changed.covers(path)) {
                    add(path);
                }
                continue;
            }
            const Reached what = reached(place.root, path);
            if (what == Reached::no) {
                continue;
            }
            add(path);
            if (what == Reached::folder) {
                walk(place.root / path, everything(options.hidden), token,
                     [&](const PathBatch& batch) {
                         for (std::size_t at = 0; at < batch.size(); ++at) {
                             add(path + "/" + std::string{batch.path(at)});
                         }
                         return !again.truncated;
                     });
            }
        }
    }
    again.entries = collector.take();
    return again;
}

}  // namespace nordend::fs
