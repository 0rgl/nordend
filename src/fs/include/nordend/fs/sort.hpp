#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "nordend/fs/entry.hpp"

namespace nordend::fs {

// Sorts names by the collation of locale ("pl_PL.UTF-8"; "" takes it from the environment, as
// setlocale does). Call it before other threads sort. False when the locale is not installed: the
// order stays as it was. Until then, names sort in the "C" order.
bool set_collation(const char* locale);

// A key whose byte order is the natural name order below.
[[nodiscard]] std::string make_sort_key(std::string_view name);

// Natural name order, as people read file names: runs of digits compare by value
// ("IMG_2" < "IMG_10"), letters by the collation (in "C": ASCII case ignored, other bytes after
// z), and a dot before letters and digits ("a.txt" < "ab.txt"). Ties fall back to plain byte
// order, so the order is total and stable across runs.
[[nodiscard]] int natural_compare(std::string_view a, std::string_view b);

// The same for entries, by their sort_key when they have one.
[[nodiscard]] int compare_names(const Entry& a, const Entry& b);

enum class SortKey : std::uint8_t {
    name,
    size,
    modified,
    type,
    folder,  // search results only: elsewhere it sorts by name
};

struct SortOrder {
    SortKey key{SortKey::name};
    bool descending{false};
    bool directories_first{true};  // directories (and links to them) before everything else
    // For SortKey::type: the type names, alphabetically ("image/jpeg" < "text/plain"); entries
    // whose name does not tell their type come last. Without it, types group in no set order.
    const MimeDatabase* mime{nullptr};

    // Strict weak order on entries; ties on size, date or type fall back to the name. By size,
    // directories compare by name among themselves.
    [[nodiscard]] bool operator()(const Entry& a, const Entry& b) const;

    [[nodiscard]] bool operator==(const SortOrder&) const = default;
};

// A directory's entries kept sorted while they arrive in chunks. Hidden entries (dotfiles) can be
// left out: they are kept aside, unsorted, and come back when they are shown again.
class Listing {
public:
    explicit Listing(SortOrder order = {}) : order_{order} {}

    // Sorts the chunk and merges it in: O(chunk log chunk + size). When sorted_by matches the
    // current order, the chunk is already sorted and only merged (or moved in if empty).
    void add(std::vector<Entry> chunk, const SortOrder* sorted_by = nullptr);

    // Removes the entries named in remove and those named like an entry of insert, then merges
    // insert in: one pass for a whole batch of changes.
    void replace(const std::unordered_set<std::string>& remove, std::vector<Entry> insert);

    // Re-sorts everything with a new order.
    void set_order(SortOrder order);

    // Shows or leaves out the hidden entries (shown at first); keep stays shown either way
    // (empty: none). Returns the names that left entries() and the names that came into it.
    struct Moved {
        std::vector<std::string> hidden;
        std::vector<std::string> shown;
    };

    Moved set_filter(bool show_hidden, std::string keep);

    // Only the entries `only` passes, besides the rule for hidden ones (a file chooser's filter,
    // nordend --pick); empty: every entry. keep stays shown either way here too.
    using Only = std::function<bool(const Entry&)>;
    Moved set_only(Only only);

    [[nodiscard]] bool has_only() const noexcept { return static_cast<bool>(only_); }

    // Lists the entry called name whatever the filters say (a name field open on it in a file
    // chooser) until hold({}), clear() or replace() removing it; empty: none.
    Moved hold(std::string name);

    [[nodiscard]] const std::string& held() const noexcept { return held_; }

    [[nodiscard]] bool shows_hidden() const noexcept { return show_hidden_; }

    void clear() {
        entries_.clear();
        hidden_.clear();
        held_.clear();
        folder_keys_.clear();
    }

    [[nodiscard]] const SortOrder& order() const noexcept { return order_; }

    // What is shown, sorted.
    [[nodiscard]] const std::vector<Entry>& entries() const noexcept { return entries_; }

    // What is left out, in no order.
    [[nodiscard]] const std::vector<Entry>& hidden() const noexcept { return hidden_; }

private:
    [[nodiscard]] bool left_out(const Entry& entry) const {
        if ((!keep_.empty() && entry.name == keep_) || (!held_.empty() && entry.name == held_)) {
            return false;
        }
        return (!show_hidden_ && entry.hidden()) || (only_ && !only_(entry));
    }

    Moved refilter();

    void merge(std::vector<Entry> chunk, bool already_sorted = false);

    void add_folder_keys(const std::vector<Entry>& entries);

    [[nodiscard]] bool before(const Entry& a, const Entry& b) const;

    struct Hash {
        using is_transparent = void;  // NOLINT(readability-identifier-naming): standard name

        std::size_t operator()(std::string_view text) const noexcept {
            return std::hash<std::string_view>{}(text);
        }
    };

    SortOrder order_;
    // For SortKey::folder: too slow to make at every comparison.
    std::unordered_map<std::string, std::string, Hash, std::equal_to<>> folder_keys_;
    std::vector<Entry> entries_;
    std::vector<Entry> hidden_;
    bool show_hidden_{true};
    std::string keep_;
    std::string held_;
    Only only_;
};

}  // namespace nordend::fs
