#pragma once

#include <atomic>
#include <filesystem>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <unordered_set>

#include "nordend/fs/transfer.hpp"

namespace nordend::fs {

// Paths, asked about with the folders above them and what is below them.
class PathSet {
public:
    void add(std::string_view path);
    // The set has path, a folder it is in or something in it.
    [[nodiscard]] bool meets(std::string_view path) const;

    [[nodiscard]] bool empty() const noexcept { return paths_.empty(); }

private:
    struct Hash {
        using is_transparent = void;  // NOLINT(readability-identifier-naming): standard name

        std::size_t operator()(std::string_view text) const noexcept {
            return std::hash<std::string_view>{}(text);
        }
    };

    using Set = std::unordered_set<std::string, Hash, std::equal_to<>>;

    Set paths_;
    Set above_;  // the folders they are in
};

// What the transfers of one undo or redo share. They run one after another, the newest file first:
// an older one whose place still holds a newer file waits for the next undo, or files would end in
// each other's places. Once one is stopped, none after it starts.
class UndoBatch {
public:
    using Run = std::function<TransferResult(const TransferRequest&)>;

    // Any thread.
    void stop() noexcept { stopped_ = true; }

    // Runs what request may do now; TransferResult::not_run when that is nothing. One thread at a
    // time.
    [[nodiscard]] TransferResult run(const TransferRequest& request, const Run& transfer);

private:
    // Takes out what waits; false when nothing is left.
    [[nodiscard]] bool leave_waiting(TransferRequest& request);
    // What request did not finish keeps its places.
    void hold_unfinished(const TransferRequest& request, const TransferResult& result);
    void hold(const std::filesystem::path& file);
    [[nodiscard]] bool waits(const std::filesystem::path& file);
    // file's folder with its links followed.
    [[nodiscard]] std::string folder_of(const std::filesystem::path& file);

    std::atomic<bool> stopped_{false};
    PathSet held_;  // folded
    std::map<std::filesystem::path, std::string> folders_;
};

}  // namespace nordend::fs
