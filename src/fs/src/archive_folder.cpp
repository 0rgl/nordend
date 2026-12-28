#include "nordend/fs/archive_folder.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <limits>
#include <mutex>
#include <sys/stat.h>
#include <utility>

#include "nordend/core/i18n.hpp"

namespace nordend::fs {

namespace {

constexpr std::size_t kMaxName = 255;
constexpr std::size_t kKeptTrees = 4;
constexpr std::size_t kMaxDepth = 256;
constexpr std::size_t kDefaultMaxTreeBytes = std::size_t{256} << 20U;  // 256 MiB
constexpr std::size_t kFolderOverhead = 128;  // folders_ node + vector header
constexpr std::size_t kPathOverhead = 96;     // by_path_ node + Entry overhead
constexpr std::size_t kIndexThreshold = 16;

std::atomic<std::size_t> tree_byte_limit{kDefaultMaxTreeBytes};

std::size_t max_tree_bytes() noexcept { return tree_byte_limit.load(std::memory_order_relaxed); }

// The folder holding path ("" for the top), and its last part.
std::pair<std::string_view, std::string_view> split_last(std::string_view path) {
    const std::size_t slash = path.rfind('/');
    if (slash == std::string_view::npos) {
        return {"", path};
    }
    return {path.substr(0, slash), path.substr(slash + 1)};
}

constexpr std::int64_t kBillion = 1'000'000'000;
constexpr std::int64_t kMostSeconds = std::numeric_limits<std::int64_t>::max() / kBillion;

std::int64_t nanoseconds(std::int64_t seconds) {
    return std::clamp(seconds, -kMostSeconds, kMostSeconds) * kBillion;
}

}  // namespace

std::optional<ArchiveLocation> find_archive(const std::filesystem::path& path) {
    std::filesystem::path prefix;
    std::filesystem::path rest;
    bool found = false;
    for (const std::filesystem::path& part : path) {
        if (found) {
            rest /= part;
            continue;
        }
        prefix /= part;
        struct stat info{};
        if (::stat(prefix.c_str(), &info) != 0) {
            return std::nullopt;
        }
        found = S_ISREG(info.st_mode);
    }
    if (!found) {
        return std::nullopt;
    }
    std::optional<std::string> inner = clean_inner_path(rest.string());
    if (!inner) {
        return std::nullopt;
    }
    return ArchiveLocation{.archive = prefix, .inner = std::move(*inner)};
}

std::optional<std::string> clean_inner_path(std::string_view path) {
    std::string clean;
    std::size_t at = 0;
    while (at <= path.size()) {
        const std::size_t slash = std::min(path.find('/', at), path.size());
        const std::string_view part = path.substr(at, slash - at);
        at = slash + 1;
        if (part.empty() || part == ".") {
            continue;
        }
        if (part == ".." || part.size() > kMaxName || part.find('\0') != std::string_view::npos) {
            return std::nullopt;
        }
        if (!clean.empty()) {
            clean += '/';
        }
        clean += part;
    }
    return clean;
}

ArchiveTree::ArchiveTree(archive::Listing listing, std::string_view own_name,
                         const MimeDatabase* mime)
    : format_{listing.format},
      failure_{listing.failure},
      detail_{std::move(listing.detail)},
      entries_{std::move(listing.entries)} {
    folders_[""];  // the top, even when empty
    const std::size_t max_bytes = max_tree_bytes();
    memory_bytes_ = kFolderOverhead;
    // Name lookup table per folder, created lazily only once a folder grows past kIndexThreshold.
    using ChildIndex = std::unordered_map<std::string, std::size_t, StringHash, std::equal_to<>>;
    std::unordered_map<const std::vector<Entry>*, ChildIndex> child_indices;

    const auto charge = [&](std::size_t bytes) {
        if (memory_bytes_ > max_bytes || bytes > max_bytes - memory_bytes_) {
            return false;
        }
        memory_bytes_ += bytes;
        return true;
    };
    const auto ensure_folder = [&](std::string_view path) -> std::vector<Entry>* {
        if (const auto it = folders_.find(path); it != folders_.end()) {
            return &it->second;
        }
        if (!charge(path.size() + kFolderOverhead)) {
            return nullptr;
        }
        return &folders_.try_emplace(std::string{path}).first->second;
    };
    const auto put_path = [&](const std::string& path, std::size_t index) {
        if (const auto it = by_path_.find(path); it != by_path_.end()) {
            it->second = index;
            return true;
        }
        if (!charge(path.size() + kPathOverhead)) {
            return false;
        }
        by_path_.emplace(path, index);
        return true;
    };
    const auto find_child = [&](std::vector<Entry>& list, std::string_view name) -> Entry* {
        if (list.size() > kIndexThreshold) {
            const auto it = child_indices.find(&list);
            if (it != child_indices.end()) {
                const auto entry_it = it->second.find(name);
                return entry_it == it->second.end() ? nullptr : &list[entry_it->second];
            }
        }
        for (Entry& entry : list) {
            if (entry.name == name) {
                return &entry;
            }
        }
        return nullptr;
    };
    const auto add_child = [&](std::vector<Entry>& list, Entry entry) {
        const std::size_t index = list.size();
        list.push_back(std::move(entry));
        if (list.size() == kIndexThreshold + 1) {
            ChildIndex& idx = child_indices[&list];
            idx.reserve(list.size() * 2);
            for (std::size_t k = 0; k < list.size(); ++k) {
                idx.emplace(list[k].name, k);
            }
        } else if (list.size() > kIndexThreshold + 1) {
            child_indices[&list].emplace(list[index].name, index);
        }
    };
    const auto too_large = [&](const char* why) {
        failure_ = archive::Failure::too_large;
        detail_ = why;
        left_out_ = 0;
        memory_bytes_ = 0;
        totals_ = {};
        std::vector<archive::Entry>{}.swap(entries_);
        by_path_ = {};
        folders_ = {};
        folders_[""];
    };
    const auto typed = [mime](Entry entry) {
        if (mime == nullptr) {
            return entry;
        }
        if (entry.is_directory()) {
            entry.mime = MimeDatabase::kDirectory;
            return entry;
        }
        // From the name only: the entry's bytes are not on disk to be looked at.
        const MimeDatabase::NameMatch match = mime->by_name(entry.name);
        entry.mime = match.mime != kUnknownMime ? match.mime : MimeDatabase::kOctetStream;
        entry.name_guess = match.certain ? kUnknownMime : match.mime;
        return entry;
    };
    // A folder and every folder above it, made up when the archive has no entry for them.
    const auto make_folders = [&](std::string_view path) {
        if (path.empty() || folders_.contains(path)) {
            return true;
        }
        std::string_view folder = path;
        while (!folder.empty()) {
            const auto [parent, name] = split_last(folder);
            std::vector<Entry>* const siblings = ensure_folder(parent);
            if (siblings == nullptr) {
                return false;
            }
            if (Entry* const existing = find_child(*siblings, name)) {
                if (existing->is_directory()) {
                    break;
                }
                ++left_out_;  // a file where a folder is: the folder wins
                Entry made;
                made.name = std::string{name};
                made.kind = EntryKind::directory;
                made.mode = 0755;
                *existing = typed(std::move(made));
                if (const auto old = by_path_.find(folder); old != by_path_.end()) {
                    const std::size_t freed = old->first.size() + kPathOverhead;
                    memory_bytes_ = memory_bytes_ > freed ? memory_bytes_ - freed : 0;
                    by_path_.erase(old);
                }
            } else {
                Entry made;
                made.name = std::string{name};
                made.kind = EntryKind::directory;
                made.mode = 0755;
                add_child(*siblings, typed(std::move(made)));
            }
            if (ensure_folder(folder) == nullptr) {
                return false;
            }
            folder = parent;
        }
        return true;
    };
    for (std::size_t i = 0; i < entries_.size(); ++i) {
        const archive::Entry& item = entries_[i];
        std::string raw = item.path;
        if (raw.empty() && format_ == archive::Format::gzip) {
            raw = own_name;
        }
        const std::optional<std::string> path = clean_inner_path(raw);
        if (!path || path->empty()) {
            ++left_out_;
            continue;
        }
        const std::size_t depth = static_cast<std::size_t>(std::ranges::count(*path, '/')) +
                                  (item.type == archive::Type::directory ? 1U : 0U);
        if (depth > kMaxDepth) {
            too_large(core::translatable("its folders are nested deeper than Nordend lists"));
            return;
        }
        const auto [parent, name] = split_last(*path);
        if (!make_folders(parent)) {
            too_large(core::translatable("its list is too large"));
            return;
        }
        Entry entry;
        entry.name = std::string{name};
        entry.mode = static_cast<std::uint16_t>(item.mode & 07777U);
        entry.modified_ns = nanoseconds(item.mtime);
        switch (item.type) {
            case archive::Type::directory:
                entry.kind = EntryKind::directory;
                break;
            case archive::Type::file:
            case archive::Type::hardlink:
                entry.kind = EntryKind::file;
                entry.size = item.size;
                break;
            case archive::Type::symlink:
                entry.kind = EntryKind::other;
                entry.is_link = true;
                break;
            case archive::Type::other:
                entry.kind = EntryKind::other;
                break;
        }
        std::vector<Entry>* const siblings = ensure_folder(parent);
        if (siblings == nullptr) {
            too_large(core::translatable("its list is too large"));
            return;
        }
        if (Entry* const existing = find_child(*siblings, name)) {
            if (existing->is_directory() && !entry.is_directory()) {
                ++left_out_;  // a file where a folder is: the folder wins
                continue;
            }
            if (existing->is_directory() && entry.is_directory()) {
                existing->mode = entry.mode;  // the archive's own entry for a folder made up before
                existing->modified_ns = entry.modified_ns;
                if (!put_path(*path, i)) {
                    too_large(core::translatable("its list is too large"));
                    return;
                }
                continue;
            }
            *existing = typed(std::move(entry));  // a later one wins, as in tar
        } else {
            add_child(*siblings, typed(std::move(entry)));
        }
        if (item.type == archive::Type::directory && ensure_folder(*path) == nullptr) {
            too_large(core::translatable("its list is too large"));
            return;
        }
        if (!put_path(*path, i)) {
            too_large(core::translatable("its list is too large"));
            return;
        }
    }
    // What it holds, as shown.
    std::string full_path;
    for (const auto& [folder, list] : folders_) {
        for (const Entry& entry : list) {
            if (entry.is_directory()) {
                ++totals_.folders;
                continue;
            }
            if (entry.is_link) {
                ++totals_.links;
            } else if (entry.kind == EntryKind::file) {
                ++totals_.files;
                totals_.bytes = totals_.bytes > UINT64_MAX - entry.size
                                    ? UINT64_MAX
                                    : totals_.bytes + entry.size;
            } else {
                ++totals_.others;
            }
            std::string_view lookup = entry.name;
            if (!folder.empty()) {
                full_path.clear();
                full_path.reserve(folder.size() + 1 + entry.name.size());
                full_path.append(folder);
                full_path.push_back('/');
                full_path.append(entry.name);
                lookup = full_path;
            }
            const auto it = by_path_.find(lookup);
            if (it == by_path_.end()) {
                continue;
            }
            const archive::Unreadable unreadable = entries_[it->second].unreadable;
            totals_.encrypted += unreadable == archive::Unreadable::encrypted ? 1 : 0;
            totals_.unsupported += unreadable == archive::Unreadable::method ? 1 : 0;
        }
    }
}

const std::vector<Entry>* ArchiveTree::folder(std::string_view inner) const {
    const auto it = folders_.find(inner);
    return it == folders_.end() ? nullptr : &it->second;
}

const archive::Entry* ArchiveTree::entry(std::string_view path) const {
    const auto it = by_path_.find(path);
    return it == by_path_.end() ? nullptr : &entries_[it->second];
}

void ArchiveTree::each_under(
    std::string_view path,
    const std::function<void(const std::string& path, const archive::Entry* entry)>& visit) const {
    const auto under = [&](const std::string& each) {
        return path.empty() || each == path ||
               (each.size() > path.size() && each.starts_with(path) && each[path.size()] == '/');
    };
    for (const auto& [each, index] : by_path_) {
        if (under(each)) {
            visit(each, &entries_[index]);
        }
    }
    for (const auto& [each, list] : folders_) {
        if (!each.empty() && under(each) && !by_path_.contains(each)) {
            visit(each, nullptr);
        }
    }
}

namespace {

struct Kept {
    std::filesystem::path archive;
    dev_t device{0};
    ino_t inode{0};
    off_t size{0};
    std::int64_t mtime_ns{0};
    const MimeDatabase* mime{nullptr};  // its entries typed with this (none: untyped)
    std::shared_ptr<const ArchiveTree> tree;
};

std::mutex kept_mutex;
std::vector<Kept> kept;  // newest last; guarded by kept_mutex

}  // namespace

std::shared_ptr<const ArchiveTree> archive_tree(const std::filesystem::path& archive,
                                                const MimeDatabase* mime,
                                                const archive::Stopped& stopped) {
    struct stat info{};
    if (::stat(archive.c_str(), &info) != 0 || !S_ISREG(info.st_mode)) {
        return std::make_shared<const ArchiveTree>(
            archive::Listing{.format = archive::Format::unknown,
                             .failure = archive::Failure::unreadable,
                             .detail = core::tr("it could not be read"),
                             .entries = {}},
            "", mime);
    }
    const std::int64_t mtime_ns =
        (static_cast<std::int64_t>(info.st_mtim.tv_sec) * 1'000'000'000) + info.st_mtim.tv_nsec;
    const auto same = [&](const Kept& each) {
        return each.archive == archive && each.device == info.st_dev && each.inode == info.st_ino &&
               each.size == info.st_size && each.mtime_ns == mtime_ns &&
               (each.mime == mime || mime == nullptr);  // untyped: any will do
    };
    {
        const std::scoped_lock lock{kept_mutex};
        const auto it = std::ranges::find_if(kept, same);
        if (it != kept.end()) {
            return it->tree;
        }
    }
    std::string own_name = archive.filename().string();
    if (own_name.size() > 3 && own_name.ends_with(".gz")) {
        own_name.resize(own_name.size() - 3);
    }
    auto tree = std::make_shared<const ArchiveTree>(archive::list_archive(archive, {}, stopped),
                                                    own_name, mime);
    if (tree->failure() == archive::Failure::none) {
        const std::scoped_lock lock{kept_mutex};
        std::erase_if(
            kept, [&](const Kept& each) { return each.archive == archive && each.mime == mime; });
        kept.push_back({.archive = archive,
                        .device = info.st_dev,
                        .inode = info.st_ino,
                        .size = info.st_size,
                        .mtime_ns = mtime_ns,
                        .mime = mime,
                        .tree = tree});
        const std::size_t limit = max_tree_bytes();
        std::size_t total_bytes = 0;
        for (const Kept& each : kept) {
            total_bytes += each.tree->memory_bytes();
        }
        while (kept.size() > 1 && (kept.size() > kKeptTrees || total_bytes > limit)) {
            total_bytes -= kept.front().tree->memory_bytes();
            kept.erase(kept.begin());
        }
    }
    return tree;
}

void forget_archive_trees() {
    const std::scoped_lock lock{kept_mutex};
    kept.clear();
}

void set_archive_tree_byte_limit(std::size_t bytes) {
    tree_byte_limit.store(bytes == 0 ? kDefaultMaxTreeBytes : bytes, std::memory_order_relaxed);
}

}  // namespace nordend::fs
