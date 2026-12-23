#pragma once

#include <cstddef>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_set>
#include <vector>

#include "nordend/core/worker_pool.hpp"
#include "nordend/fs/entry.hpp"
#include "nordend/fs/mime.hpp"

// Find Files results shown as a folder (#217). It has a path of its own,
// "search:///?*.ORF/home/me/Photos", so history and tabs keep it like any other folder. No file is
// at that path, and an operation given it by mistake finds nothing.
namespace nordend::fs {

// The most results a search shows.
inline constexpr std::size_t kMaxSearchResults = 10'000;

struct SearchPlace {
    std::filesystem::path root;  // the folder searched; empty: not a search
    std::string query;
};

[[nodiscard]] std::filesystem::path search_path(const std::filesystem::path& root,
                                                std::string_view query);
[[nodiscard]] SearchPlace search_place(const std::filesystem::path& path);
[[nodiscard]] bool is_search(const std::filesystem::path& path);

// Names that contain every word typed, in any order, or match it as a glob when it has "*" or "?".
// Case does not matter (ASCII). Not thread-safe: one per thread.
class NameQuery {
public:
    explicit NameQuery(std::string_view query);

    [[nodiscard]] bool empty() const noexcept { return words_.empty() && globs_.empty(); }

    [[nodiscard]] bool matches(std::string_view name);

private:
    std::vector<std::string> words_;  // lowercase
    std::vector<std::string> globs_;
    std::string name_;
};

struct SearchOptions {
    std::shared_ptr<const MimeDatabase> mime;
    std::filesystem::path
        fstab{};  // NOLINT(readability-redundant-member-init): as ReadOptions::fstab
    bool hidden{false};
    std::size_t limit{kMaxSearchResults};
};

struct SearchResult {
    std::error_code error;  // the folder cannot be read
    std::string problem;    // what is wrong, when error does not tell
    bool truncated{false};  // more match than the limit
};

// Entry::name is the path below place.root ("Trip/P1.ORF"); type and sort key are the last part's.
// The nearest folders come first. Blocking: workers only.
SearchResult search_folder(const SearchPlace& place, const SearchOptions& options,
                           const core::CancelToken& token,
                           const std::function<void(std::vector<Entry>)>& on_found);

// Paths below the searched folder that an operation may have changed.
class ChangedPaths {
public:
    explicit ChangedPaths(std::vector<std::string> paths);

    [[nodiscard]] const std::vector<std::string>& paths() const noexcept { return paths_; }

    // path is one of them, inside one, or a darktable sidecar of one.
    [[nodiscard]] bool covers(std::string_view path) const;

private:
    struct Hash {
        using is_transparent = void;  // NOLINT(readability-identifier-naming): standard name

        std::size_t operator()(std::string_view text) const noexcept {
            return std::hash<std::string_view>{}(text);
        }
    };

    using Names = std::unordered_set<std::string, Hash, std::equal_to<>>;

    std::vector<std::string> paths_;
    Names all_;
    Names stems_;  // without the extension
};

struct FoundAgain {
    std::vector<Entry> entries;
    bool truncated{false};  // more match than the limit
};

// What matches now among the paths changed covers, each once. Blocking: workers only.
FoundAgain search_again(const SearchPlace& place, const ChangedPaths& changed,
                        const SearchOptions& options, const core::CancelToken& token);

}  // namespace nordend::fs
