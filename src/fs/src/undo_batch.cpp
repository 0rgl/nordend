#include "nordend/fs/undo_batch.hpp"

#include <algorithm>
#include <iterator>
#include <optional>
#include <ranges>
#include <span>
#include <system_error>
#include <utility>
#include <vector>

#include "names.hpp"
#include "nordend/fs/trash.hpp"
#include "trash_files.hpp"

namespace nordend::fs {
namespace {

// Where a file of request is now, and where it goes when that is not a new name in a trash.
std::vector<std::filesystem::path> places_of(const TransferRequest& request,
                                             const std::string& name) {
    std::filesystem::path file = request.source / name;
    if (request.kind == TransferKind::restore) {
        const std::optional<TrashInfo> info = info_of(file);
        return info ? std::vector{file, info->original} : std::vector{file};
    }
    if (request.kind == TransferKind::move) {
        const auto other = request.new_names.find(name);
        return {std::move(file),
                request.destination / (other == request.new_names.end() ? name : other->second)};
    }
    return {std::move(file)};
}

// The photo at the front of kept with its sidecars.
std::span<const KeptFile> first_photo(std::span<const KeptFile> kept) {
    const auto next = std::ranges::find(kept | std::views::drop(1), false, &KeptFile::sidecar);
    return kept.first(static_cast<std::size_t>(next - kept.begin()));
}

}  // namespace

void PathSet::add(std::string_view path) {
    paths_.emplace(path);
    for (std::size_t end = path.rfind('/'); end != 0 && end != std::string_view::npos;
         end = path.rfind('/', end - 1)) {
        if (!above_.emplace(path.substr(0, end)).second) {
            break;
        }
    }
}

bool PathSet::meets(std::string_view path) const {
    if (above_.contains(path)) {
        return true;
    }
    for (std::size_t end = path.size(); end != 0 && end != std::string_view::npos;
         end = path.rfind('/', end - 1)) {
        if (paths_.contains(path.substr(0, end))) {
            return true;
        }
    }
    return false;
}

TransferResult UndoBatch::run(const TransferRequest& request, const Run& transfer) {
    TransferResult result;
    if (stopped_) {
        result.not_run = true;
        return result;
    }
    if (held_.empty()) {
        result = transfer(request);
    } else {
        TransferRequest now = request;
        if (leave_waiting(now)) {
            result = transfer(now);
        } else {
            result.not_run = true;
        }
    }
    if (result.cancelled) {
        stop();
    } else {
        hold_unfinished(request, result);
    }
    return result;
}

bool UndoBatch::leave_waiting(TransferRequest& request) {
    std::unordered_set<std::string> waiting;  // photos of kept, by name
    std::vector<KeptFile> kept;
    for (std::span<const KeptFile> rest = request.kept; !rest.empty();) {
        const std::span<const KeptFile> photo = first_photo(rest);
        rest = rest.subspan(photo.size());
        if (std::ranges::any_of(photo, [this](const KeptFile& file) {
                return waits(file.to) || waits(file.from);
            })) {
            waiting.insert(photo.front().to.filename().string());
        } else {
            kept.insert(kept.end(), photo.begin(), photo.end());
        }
    }
    const bool own = request.kept.empty();  // else names are the photos of kept
    std::erase_if(request.names, [&](const std::string& name) {
        return own ? std::ranges::any_of(places_of(request, name),
                                         [this](const auto& place) { return waits(place); })
                   : waiting.contains(name);
    });
    request.kept = std::move(kept);
    return !request.names.empty() || !request.kept.empty();
}

void UndoBatch::hold_unfinished(const TransferRequest& request, const TransferResult& result) {
    std::unordered_set<std::string_view> settled;
    for (const std::filesystem::path& key : result.settled) {
        settled.insert(key.native());
    }
    for (const KeptFile& file : request.kept) {
        if (!settled.contains(file.key().native())) {
            hold(file.to);
            hold(file.from);
        }
    }
    if (request.kept.empty()) {
        for (const std::string& name : request.names) {
            if (!settled.contains((request.source / name).native())) {
                std::ranges::for_each(places_of(request, name),
                                      [this](const auto& place) { hold(place); });
            }
        }
    }
    for (const PlacedItem& sidecar : result.left) {
        hold(sidecar.from);
        hold(sidecar.to);
    }
}

void UndoBatch::hold(const std::filesystem::path& file) {
    const std::string folder = folder_of(file);
    const std::string name = file.filename().string();
    held_.add(folder + folded(name));
    for (const std::string& photo : photos_of(name)) {
        held_.add(folder + photo);  // it would take the sidecar along
    }
}

bool UndoBatch::waits(const std::filesystem::path& file) {
    const std::string folder = folder_of(file);
    const std::string name = file.filename().string();
    return held_.meets(folder + folded(name)) ||
           std::ranges::any_of(photos_of(name), [&](const std::string& photo) {
               return held_.meets(folder + photo);  // one of its own may be left beside it
           });
}

std::string UndoBatch::folder_of(const std::filesystem::path& file) {
    const auto [it, added] = folders_.try_emplace(file.parent_path());
    if (added) {
        std::error_code error;
        const std::filesystem::path real = std::filesystem::weakly_canonical(it->first, error);
        it->second = folded((error ? it->first : real).string());
        if (!it->second.ends_with('/')) {
            it->second += '/';
        }
    }
    return it->second;
}

}  // namespace nordend::fs
