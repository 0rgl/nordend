#include "nordend/views/undo.hpp"

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <format>
#include <functional>
#include <iterator>
#include <map>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unordered_set>
#include <utility>
#include <vector>

#include "nordend/core/i18n.hpp"
#include "nordend/fs/operations.hpp"
#include "nordend/fs/undo_batch.hpp"

namespace nordend::views {

std::vector<fs::PlacedItem> newest_first(const std::vector<fs::PlacedItem>& items) {
    return {items.rbegin(), items.rend()};
}

std::vector<fs::KeptFile> newest_first(const std::vector<fs::KeptFile>& kept) {
    std::vector<fs::KeptFile> reversed;
    reversed.reserve(kept.size());
    for (auto end = kept.end(); end != kept.begin();) {
        auto photo = std::prev(end);
        while (photo->sidecar && photo != kept.begin()) {
            --photo;
        }
        reversed.insert(reversed.end(), photo, end);
        end = photo;
    }
    return reversed;
}

namespace {

// paths has path or a folder it is in.
bool within(const std::unordered_set<std::string_view>& paths, std::string_view path) {
    for (std::size_t end = path.size(); end != 0 && end != std::string_view::npos;
         end = path.rfind('/', end - 1)) {
        if (paths.contains(path.substr(0, end))) {
            return true;
        }
    }
    return false;
}

}  // namespace

void leave_unfinished(std::optional<FileOperation>& operation,
                      const std::vector<std::filesystem::path>& settled,
                      std::vector<fs::PlacedItem> left) {
    if (!operation || settled.empty()) {
        return;
    }
    std::unordered_set<std::string_view> done;
    for (const std::filesystem::path& key : settled) {
        done.insert(key.native());
    }
    std::erase_if(operation->items,
                  [&](const fs::PlacedItem& item) { return done.contains(item.to.native()); });
    // Those in a folder that is left go with it.
    std::unordered_set<std::string_view> folders;
    for (const fs::PlacedItem& item : operation->items) {
        folders.insert(item.to.native());
    }
    std::erase_if(left,
                  [&](const fs::PlacedItem& item) { return within(folders, item.to.native()); });
    std::erase_if(operation->changed_names,
                  [&](const fs::ChangedName& changed) { return within(done, changed.path); });
    std::vector<fs::KeptFile> kept;
    bool photo_left = false;
    for (fs::KeptFile& file : operation->kept) {
        const bool stays = !done.contains(file.key().native());
        if (!file.sidecar) {
            photo_left = stays;
        }
        if (stays) {
            file.sidecar = photo_left && file.sidecar;
            kept.push_back(std::move(file));
        }
    }
    operation->kept = std::move(kept);
    operation->items.insert(operation->items.end(), std::make_move_iterator(left.begin()),
                            std::make_move_iterator(left.end()));
    if (operation->items.empty() && operation->kept.empty()) {
        operation.reset();
    }
}

void add_part(std::optional<FileOperation>& operation, FileOperation part) {
    if (!operation) {
        operation = std::move(part);
        return;
    }
    const auto append = [](auto& to, auto& from) {
        to.insert(to.end(), std::make_move_iterator(from.begin()),
                  std::make_move_iterator(from.end()));
    };
    append(operation->items, part.items);
    append(operation->strangers, part.strangers);
    append(operation->kept, part.kept);
    append(operation->changed_names, part.changed_names);
    operation->replaced += part.replaced;
    operation->changed_names_lost += part.changed_names_lost;
    if (operation->created_folder.empty()) {
        operation->created_folder = std::move(part.created_folder);
    }
}

namespace {

std::filesystem::path replace_folder_prefix(const std::filesystem::path& path,
                                            const std::filesystem::path& from,
                                            const std::filesystem::path& to) {
    const std::string_view p = path.native();
    const std::string_view f = from.native();
    if (p == f) {
        return to;
    }
    if (p.starts_with(f)) {
        const std::string_view rest = p.substr(f.size());
        if (rest.starts_with('/')) {
            std::string replaced = to.native();
            replaced.append(rest);
            return std::filesystem::path{std::move(replaced)};
        }
    }
    return path;
}

}  // namespace

void rename_created_folder(FileOperation& operation, const std::filesystem::path& from,
                           const std::filesystem::path& to) {
    operation.created_folder = replace_folder_prefix(operation.created_folder, from, to);
    for (fs::PlacedItem& item : operation.items) {
        item.to = replace_folder_prefix(item.to, from, to);
    }
    for (std::filesystem::path& stranger : operation.strangers) {
        stranger = replace_folder_prefix(stranger, from, to);
    }
    for (fs::KeptFile& file : operation.kept) {
        file.to = replace_folder_prefix(file.to, from, to);
    }
    for (fs::ChangedName& changed : operation.changed_names) {
        changed.path = replace_folder_prefix(changed.path, from, to).native();
    }
}

namespace {

template <typename File>
std::vector<std::vector<File>> turns_of(std::vector<File> files, const auto& follows) {
    std::vector<std::vector<File>> turns;
    const auto beside_first = [&files](const File& file) {
        return file.to.parent_path() == files.front().to.parent_path() &&
               file.from.parent_path() == files.front().from.parent_path();
    };
    if (files.empty() || std::ranges::all_of(files, beside_first)) {
        if (!files.empty()) {
            turns.push_back(std::move(files));  // nearly always: names of one folder differ
        }
        return turns;
    }
    fs::PathSet from;
    fs::PathSet to;
    for (auto first = files.begin(); first != files.end();) {
        const auto last = std::find_if_not(std::next(first), files.end(), follows);
        if (turns.empty() || std::any_of(first, last, [&](const File& file) {
                return from.meets(file.from.native()) || to.meets(file.to.native());
            })) {
            turns.emplace_back();
            from = {};
            to = {};
        }
        for (; first != last; ++first) {
            from.add(first->from.native());
            to.add(first->to.native());
            turns.back().push_back(std::move(*first));
        }
    }
    return turns;
}

}  // namespace

std::vector<std::vector<fs::PlacedItem>> in_turns(std::vector<fs::PlacedItem> placed) {
    return turns_of(std::move(placed), [](const fs::PlacedItem& /*item*/) { return false; });
}

std::vector<std::vector<fs::KeptFile>> in_turns(std::vector<fs::KeptFile> kept) {
    return turns_of(std::move(kept), [](const fs::KeptFile& file) { return file.sidecar; });
}

std::vector<fs::TransferRequest> move_back(const FileOperation& operation, bool redo) {
    std::vector<fs::TransferRequest> moves;
    std::map<std::pair<std::filesystem::path, std::filesystem::path>, std::size_t> places;
    std::map<std::string, std::size_t, std::less<>> move_of;  // by where an item is
    const auto move_for = [&](const auto& file) {
        const std::pair folders{file.to.parent_path(), file.from.parent_path()};
        const auto [it, added] = places.try_emplace(folders, moves.size());
        if (added) {
            moves.push_back({.kind = fs::TransferKind::move,
                             .source = folders.first,
                             .names = {},
                             .destination = folders.second,
                             .make_destination = true});
        }
        return it->second;
    };
    const auto add_name = [](fs::TransferRequest& move, const auto& file) {
        std::string name = file.to.filename().string();
        std::string before = file.from.filename().string();
        if (name != before) {
            move.new_names.emplace(name, std::move(before));
        }
        move.names.push_back(std::move(name));
    };
    for (const std::vector<fs::PlacedItem>& turn : in_turns(newest_first(operation.items))) {
        places.clear();
        for (const fs::PlacedItem& item : turn) {
            const std::size_t move = move_for(item);
            add_name(moves[move], item);
            if (!operation.changed_names.empty()) {
                move_of.insert_or_assign(item.to.native(), move);
            }
        }
    }
    const std::size_t items = moves.size();
    for (const std::vector<fs::KeptFile>& turn : in_turns(newest_first(operation.kept))) {
        places.clear();
        for (const fs::KeptFile& file : turn) {
            fs::TransferRequest& move = moves[move_for(file)];
            move.kept.push_back(file);
            if (!file.sidecar) {
                add_name(move, file);  // a sidecar follows its photo
            }
        }
    }
    for (const fs::ChangedName& changed : operation.changed_names) {
        std::string_view above = changed.path;
        for (std::size_t slash = above.rfind('/'); slash != std::string_view::npos;
             slash = above.rfind('/')) {
            above = above.substr(0, slash);
            if (const auto it = move_of.find(above); it != move_of.end()) {
                moves[it->second].give_back.push_back(changed);
                break;
            }
        }
    }
    // Sidecars that do not follow their photos, by folder.
    std::map<std::filesystem::path, std::vector<std::string>> apart;
    for (const std::filesystem::path& stranger : operation.strangers) {
        apart[stranger.parent_path()].push_back(stranger.filename().string());
    }
    for (const fs::PlacedItem& item : operation.items) {
        if (item.to.extension() == ".xmp") {  // it has a place of its own to go to
            apart[item.to.parent_path()].push_back(item.to.filename().string());
        }
    }
    std::map<std::filesystem::path, fs::SidecarIndex> sidecars;
    for (const auto& [folder, names] : apart) {
        sidecars.emplace(folder, names);
    }
    for (fs::TransferRequest& move : moves) {
        if (const auto it = sidecars.find(move.source); it != sidecars.end()) {
            for (const std::string& name : move.names) {
                for (const std::string& sidecar : it->second.of(name)) {
                    move.strangers.push_back(move.source / sidecar);
                }
            }
        }
    }
    if (!redo) {
        std::ranges::rotate(moves, moves.begin() + static_cast<std::ptrdiff_t>(items));
    }
    return moves;
}

std::size_t replaced_files(const FileOperation& operation) {
    std::size_t count = 0;
    bool counted = false;  // a photo and its sidecars are one
    for (const fs::KeptFile& file : operation.kept) {
        counted = counted && file.sidecar;
        if (!counted && !file.trashed.empty()) {
            ++count;
            counted = true;
        }
    }
    return count;
}

std::string describe(const FileOperation& operation) {
    // A move's kept files moved too; others only traded places, which replaced_files() tells.
    std::vector<fs::PlacedItem> items = operation.items;
    if (operation.kind == FileOperation::Kind::move) {
        for (const fs::KeptFile& file : operation.kept) {
            if (!file.sidecar) {
                items.push_back({.from = file.from, .to = file.to});
            }
        }
    }
    const std::size_t count = items.size() + operation.replaced;
    if (count == 0) {
        return {};
    }
    const bool named = count == 1 && items.size() == 1;
    std::string what = named ? std::format("“{}”", items.front().to.filename().string())
                             : core::trnf("{} item", "{} items", count, count);
    switch (operation.kind) {
        case FileOperation::Kind::rename:
            if (named) {
                return core::trf("“{}” is “{}” again", items.front().from.filename().string(),
                                 items.front().to.filename().string());
            }
            return core::trnf("{} item renamed", "{} items renamed", count, count);
        case FileOperation::Kind::trash:
            if (named) {
                return core::trf("“{}” moved to the trash", items.front().from.filename().string());
            }
            return core::trf("{} moved to the trash", what);
        case FileOperation::Kind::restore:
            return core::trf("{} restored", what);
        case FileOperation::Kind::copy:
        case FileOperation::Kind::move:
            if (!items.empty()) {
                return core::trf("{} back in {}", what,
                                 items.front().to.parent_path().filename().string());
            }
            break;
        case FileOperation::Kind::create:
            return core::trf("{} made", what);
        case FileOperation::Kind::erase:
            break;
        case FileOperation::Kind::permissions: {
            const bool runs =
                !operation.modes.empty() && (operation.modes.front().after & S_IXUSR) != 0;
            if (count == 1) {
                return runs ? core::trf("{} can run as a program", what)
                            : core::trf("{} can no longer run as a program", what);
            }
            return runs ? core::trf("{} can run as programs", what)
                        : core::trf("{} can no longer run as programs", what);
        }
    }
    return what;
}

}  // namespace nordend::views
