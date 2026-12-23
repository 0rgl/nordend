#include "nordend/views/file_finder.hpp"

#include <algorithm>
#include <string_view>
#include <utility>

#include "nordend/core/i18n.hpp"
#include "nordend/views/fuzzy.hpp"

namespace nordend::views {
namespace {

// The order of results: the rank (tier, depth, score), then the shorter path, then the path.
bool better_entry(const PathRank& rank, std::string_view path, const PathRank& other_rank,
                  std::string_view other_path) noexcept {
    if (rank != other_rank) {
        return better_rank(rank, other_rank);
    }
    if (path.size() != other_path.size()) {
        return path.size() < other_path.size();
    }
    return path < other_path;
}

bool better(const FoundFile& a, const FoundFile& b) noexcept {
    return better_entry(a.rank, a.path, b.rank, b.path);
}

std::string count(std::size_t n) {
    // "12 345": groups of three, as the status bar writes them.
    std::string digits = std::to_string(n);
    for (std::ptrdiff_t at = static_cast<std::ptrdiff_t>(digits.size()) - 3; at > 0; at -= 3) {
        digits.insert(static_cast<std::size_t>(at), " ");
    }
    return digits;
}

void merge_results(std::vector<FoundFile>& target, std::vector<FoundFile> found) {
    if (found.empty()) {
        return;
    }
    if (target.empty()) {
        if (found.size() > FileFinder::kMaxResults) {
            found.resize(FileFinder::kMaxResults);
        }
        target = std::move(found);
        return;
    }
    const std::size_t limit = std::min(target.size() + found.size(), FileFinder::kMaxResults);
    std::vector<FoundFile> merged;
    merged.reserve(limit);
    std::size_t i = 0;
    std::size_t j = 0;
    while (merged.size() < limit && i < target.size() && j < found.size()) {
        if (better(found[j], target[i])) {
            merged.push_back(std::move(found[j++]));
        } else {
            merged.push_back(std::move(target[i++]));
        }
    }
    while (merged.size() < limit && i < target.size()) {
        merged.push_back(std::move(target[i++]));
    }
    while (merged.size() < limit && j < found.size()) {
        merged.push_back(std::move(found[j++]));
    }
    target = std::move(merged);
}

}  // namespace

std::vector<FoundFile> match_paths(const std::vector<std::shared_ptr<const fs::PathBatch>>& batches,
                                   const std::string& query, std::size_t limit,
                                   const core::CancelToken& token) {
    FuzzyQuery fuzzy{query};
    std::vector<FoundFile> best;  // a heap: the worst kept on top
    const auto worse = [](const FoundFile& a, const FoundFile& b) { return better(a, b); };
    for (const std::shared_ptr<const fs::PathBatch>& batch : batches) {
        if (token.cancelled()) {
            return {};
        }
        for (std::size_t i = 0; i < batch->size(); ++i) {
            const std::string_view path = batch->path(i);
            const std::optional<PathRank> rank = fuzzy.path_rank(path);
            if (!rank) {
                continue;
            }
            if (best.size() == limit) {
                const FoundFile& last = best.front();
                if (!better_entry(*rank, path, last.rank, last.path)) {
                    continue;
                }
                std::ranges::pop_heap(best, worse);
                best.pop_back();
            }
            best.push_back(
                {.path = std::string{path}, .directory = batch->directory(i), .rank = *rank});
            std::ranges::push_heap(best, worse);
        }
    }
    std::ranges::sort(best, better);
    return best;
}

FileFinder::FileFinder(core::WorkerPool& pool, std::function<void()> changed,
                       fs::WalkOptions options)
    : pool_{pool}, changed_{std::move(changed)}, options_{options} {}

FileFinder::~FileFinder() {
    *alive_ = false;
    scan_token_.cancel();
    for (const core::CancelToken& token : match_tokens_) {
        token.cancel();
    }
}

void FileFinder::start(const std::filesystem::path& root, bool hidden) {
    scan_token_.cancel();
    ++generation_;
    for (const core::CancelToken& token : match_tokens_) {
        token.cancel();
    }
    match_tokens_.clear();
    matching_ = 0;
    pending_shares_ = 0;
    pending_.clear();
    root_ = root;
    batches_.clear();
    entries_ = 0;
    walked_ = {};
    results_.clear();
    scanning_ = true;
    fs::WalkOptions options = options_;
    options.hidden = hidden;
    scan_token_ = pool_.submit_streaming(
        core::Priority::visible,
        [root, options](const core::CancelToken& token, auto emit) {
            return fs::walk(root, options, token, [&emit](fs::PathBatch batch) {
                emit(std::make_shared<const fs::PathBatch>(std::move(batch)));
                return true;
            });
        },
        [this, alive = alive_](Batch batch) {
            if (!*alive) {
                return;
            }
            entries_ += batch->size();
            batches_.push_back(batch);
            if (FuzzyQuery{query_}.empty()) {
                fill_nearest();
            } else {
                match({std::move(batch)}, false);  // the new entries for the query typed
            }
            changed_();
        },
        [this, alive = alive_](const fs::WalkResult& result) {
            if (!*alive) {
                return;
            }
            scanning_ = false;
            walked_ = result;
            changed_();
        });
}

void FileFinder::set_query(const std::string& query) {
    if (query == query_) {
        return;
    }
    query_ = query;
    ++generation_;
    for (const core::CancelToken& token : match_tokens_) {
        token.cancel();
    }
    match_tokens_.clear();
    matching_ = 0;
    pending_shares_ = 0;
    pending_.clear();
    if (FuzzyQuery{query_}.empty()) {
        fill_nearest();
        changed_();
    } else if (batches_.empty()) {
        results_.clear();
        changed_();
    } else {
        // Spread over the workers: a share of the batches each.
        const std::size_t shares =
            std::clamp<std::size_t>(pool_.thread_count(), 1, batches_.size());
        std::vector<std::vector<Batch>> parts(shares);
        for (std::size_t i = 0; i < batches_.size(); ++i) {
            parts[i % shares].push_back(batches_[i]);
        }
        for (std::vector<Batch>& part : parts) {
            match(std::move(part), true);
        }
    }
}

void FileFinder::match(std::vector<Batch> batches, bool from_replace) {
    ++matching_;
    if (from_replace) {
        ++pending_shares_;
    }
    match_tokens_.push_back(pool_.submit(
        core::Priority::visible,
        [batches = std::move(batches), query = query_](const core::CancelToken& token) {
            return match_paths(batches, query, kMaxResults, token);
        },
        [this, alive = alive_, generation = generation_,
         from_replace](std::vector<FoundFile> found) {
            if (!*alive || generation != generation_) {
                return;
            }
            --matching_;
            if (from_replace) {
                --pending_shares_;
            }
            if (pending_shares_ > 0 || from_replace) {
                merge_results(pending_, std::move(found));
                if (pending_shares_ == 0) {
                    results_ = std::exchange(pending_, {});
                    changed_();
                }
                return;
            }
            merge_results(results_, std::move(found));
            changed_();
        }));
}

void FileFinder::fill_nearest() {
    if (!FuzzyQuery{query_}.empty()) {
        return;
    }
    results_.clear();
    for (const Batch& batch : batches_) {
        for (std::size_t i = 0; i < batch->size() && results_.size() < kMaxResults; ++i) {
            results_.push_back({.path = std::string{batch->path(i)},
                                .directory = batch->directory(i),
                                .rank = {}});
        }
        if (results_.size() == kMaxResults) {
            break;
        }
    }
}

std::string FileFinder::status() const {
    if (scanning_) {
        return core::trnf("Searching… {} item", "Searching… {} items", entries_, count(entries_));
    }
    if (walked_.truncated) {
        return core::trnf("Stopped at {} item", "Stopped at {} items", entries_, count(entries_));
    }
    return core::trnf("{} item", "{} items", entries_, count(entries_));
}

std::size_t FileFinder::bytes() const noexcept {
    std::size_t total = 0;
    for (const Batch& batch : batches_) {
        total += batch->bytes();
    }
    return total;
}

}  // namespace nordend::views
