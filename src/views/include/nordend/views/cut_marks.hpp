#pragma once

#include <filesystem>
#include <string>
#include <unordered_set>

#include "nordend/fs/entry.hpp"

namespace nordend::views {

// The entries cut with Ctrl+X and not pasted yet: the views draw them faded.
struct CutMarks {
    std::filesystem::path directory;        // empty: nothing is cut
    std::unordered_set<std::string> names;  // or paths below directory

    // Search results also show what was cut in its own folder, and the other way round.
    [[nodiscard]] bool holds(const std::filesystem::path& folder, const fs::Entry& entry) const {
        if (names.empty() || folder == directory) {
            return names.contains(entry.name);
        }
        return names.contains((folder / entry.name).lexically_relative(directory).string());
    }
};

}  // namespace nordend::views
