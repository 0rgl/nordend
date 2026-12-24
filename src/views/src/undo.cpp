#include "nordend/views/undo.hpp"

#include <cstddef>
#include <filesystem>
#include <format>
#include <map>
#include <string_view>
#include <sys/stat.h>
#include <unordered_map>
#include <utility>

#include "nordend/core/i18n.hpp"

namespace nordend::views {

std::vector<fs::TransferRequest> move_back(const FileOperation& operation) {
    std::vector<fs::TransferRequest> moves;
    std::map<std::pair<std::filesystem::path, std::filesystem::path>, std::size_t> places;
    std::unordered_map<std::string_view, std::size_t> move_of;  // by where an item is
    for (const fs::PlacedItem& item : operation.items) {
        const std::pair folders{item.to.parent_path(), item.from.parent_path()};
        const auto [it, added] = places.try_emplace(folders, moves.size());
        if (added) {
            moves.push_back({.kind = fs::TransferKind::move,
                             .source = folders.first,
                             .names = {},
                             .destination = folders.second,
                             .make_destination = true});
        }
        fs::TransferRequest& move = moves[it->second];
        std::string name = item.to.filename().string();
        std::string before = item.from.filename().string();
        if (name != before) {
            move.new_names.emplace(name, std::move(before));
        }
        move.names.push_back(std::move(name));
        move_of.emplace(item.to.native(), it->second);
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
    return moves;
}

std::string describe(const FileOperation& operation) {
    const std::size_t count = operation.items.size() + operation.replaced;
    const bool named = count == 1 && operation.items.size() == 1;
    std::string what = named ? std::format("“{}”", operation.items.front().to.filename().string())
                             : core::trnf("{} item", "{} items", count, count);
    switch (operation.kind) {
        case FileOperation::Kind::rename:
            if (named) {
                return core::trf("“{}” is “{}” again",
                                 operation.items.front().from.filename().string(),
                                 operation.items.front().to.filename().string());
            }
            return core::trnf("{} item renamed", "{} items renamed", count, count);
        case FileOperation::Kind::trash:
            if (named) {
                return core::trf("“{}” moved to the trash",
                                 operation.items.front().from.filename().string());
            }
            return core::trf("{} moved to the trash", what);
        case FileOperation::Kind::restore:
            return core::trf("{} restored", what);
        case FileOperation::Kind::copy:
        case FileOperation::Kind::move:
            if (!operation.items.empty()) {
                return core::trf("{} back in {}", what,
                                 operation.items.front().to.parent_path().filename().string());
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
