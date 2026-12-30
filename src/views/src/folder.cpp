#include "nordend/views/folder.hpp"

#include <algorithm>
#include <array>
#include <exception>
#include <format>
#include <iterator>
#include <string_view>
#include <sys/stat.h>
#include <utility>
#include <vector>

#include "nordend/core/log.hpp"
#include "nordend/core/utf8.hpp"

namespace nordend::views {
namespace {

// Sniffing batches stay small so a fast scroll does not queue minutes of reads.
constexpr std::size_t kMaxSniffBatch = 64;

bool hidden_name(const std::string& name) { return !name.empty() && name.front() == '.'; }

}  // namespace

Folder::Folder(core::EventLoop& loop, core::WorkerPool& pool, fs::DirectoryWatcher& watcher,
               std::shared_ptr<const fs::MimeDatabase> mime, std::filesystem::path directory,
               std::function<void()> redraw, bool show_hidden, fs::Listing::Only only,
               std::filesystem::path mount_table, fs::SortOrder order)
    : pool_{pool},
      mime_{std::move(mime)},
      redraw_{std::move(redraw)},
      model_{loop, pool, watcher, mime_} {
    model_.set_order(order);
    model_.set_change_handler([this](const fs::ModelChange& change) { on_change(change); });
    model_.set_mount_table(std::move(mount_table));
    model_.set_filter(show_hidden, {});
    model_.set_only(std::move(only));
    model_.open(std::move(directory));
}

Folder::~Folder() {
    *alive_ = false;
    if (on_destroy_) {
        try {
            on_destroy_(entries().size() + hidden_count());
        } catch (const std::exception& error) {
            log::warn("folder: destroy handler failed: {}", error.what());
        }
    }
}

const fs::Entry* Folder::cursor_entry() const {
    return cursor_index_ ? &entries()[*cursor_index_] : nullptr;
}

const fs::Entry* Folder::single_selection() const {
    const fs::Entry* const entry = cursor_entry();
    if (entry == nullptr || selected_.size() != 1 || !selected_.contains(entry->name)) {
        return nullptr;
    }
    return entry;
}

std::vector<std::string> Folder::selected_names() const {
    std::vector<std::string> names;
    names.reserve(selected_.size());
    for (const fs::Entry& entry : entries()) {
        if (selected_.contains(entry.name)) {
            names.push_back(entry.name);
        }
    }
    return names;
}

const SelectionSummary& Folder::summary() const {
    if (!summary_) {
        SelectionSummary summary;
        for (const fs::Entry& entry : entries()) {
            if (!selected_.contains(entry.name)) {
                continue;
            }
            if (entry.is_directory()) {
                ++summary.folders;
            } else {
                ++summary.files;
                summary.bytes = summary.bytes > UINT64_MAX - entry.size
                                    ? UINT64_MAX
                                    : summary.bytes + entry.size;
            }
        }
        summary_ = summary;
    }
    return *summary_;
}

Folder::Reveal Folder::take_reveal() noexcept {
    const Reveal reveal = cursor_index_ ? reveal_ : Reveal::none;
    reveal_ = Reveal::none;
    return reveal;
}

void Folder::selection_changed() {
    summary_.reset();
    redraw_();
    if (changed_) {
        changed_();
    }
}

void Folder::set_order(const fs::SortOrder& order) {
    if (order == this->order()) {
        return;  // already so: no re-sort, no jump
    }
    model_.set_order(order);
    reveal_ = Reveal::jump;
    redraw_();
}

void Folder::on_change(const fs::ModelChange& change) {
    const bool selection_was = !selected_.empty();
    const std::string cursor_was = cursor_name_;
    const std::string anchor_was = anchor_;
    for (const std::string& name : change.removed) {
        sniffed_.erase(name);
        selected_.erase(name);
        if (name == anchor_) {
            anchor_.clear();
        }
        if (name == cursor_name_ && is_trash()) {
            cursor_name_.clear();  // the name may be another item's now
        }
    }
    for (const std::string& name : change.updated) {
        sniffed_.erase(name);  // the content may be different now
    }
    const std::vector<fs::Entry>& list = entries();
    std::optional<std::unordered_set<std::string_view>> shown_names;
    const auto visible = [&](std::string_view name) {
        if (!shown_names) {
            shown_names.emplace();
            shown_names->reserve(list.size());
            for (const fs::Entry& entry : list) {
                shown_names->insert(entry.name);
            }
        }
        return shown_names->contains(name);
    };
    // All at once: one's new name may be another's old one; hidden ones drop out.
    std::vector<std::string> selected;
    for (const auto& [from, to] : change.renamed) {
        sniffed_.erase(from);
        const bool was_selected = selected_.erase(from) > 0;
        const bool was_cursor = from == cursor_was;
        const bool was_anchor = from == anchor_was;
        if (!was_selected && !was_cursor && !was_anchor) {
            continue;
        }
        const bool shown = visible(to);
        if (was_selected && shown) {
            selected.push_back(to);
        }
        if (was_cursor) {
            cursor_name_ = shown ? to : std::string{};
        }
        if (was_anchor) {
            anchor_ = shown ? to : std::string{};
        }
    }
    selected_.insert(selected.begin(), selected.end());

    const bool had_cursor = !cursor_was.empty();
    const bool had_selection = selection_was || !selected_.empty();
    // A reset (reload after lost events) is followed by a new load: wait for it.
    const bool final_listing = model_.error() || (!change.reset && !model_.loading());
    const std::optional<std::size_t> before = cursor_index_;
    cursor_index_.reset();
    if (!cursor_name_.empty()) {
        const auto it = std::ranges::find(list, cursor_name_, &fs::Entry::name);
        if (it != list.end()) {
            cursor_index_ = static_cast<std::size_t>(it - list.begin());
            if (!before) {
                reveal_ = Reveal::jump;  // it just landed
            }
        } else if (final_listing && !cursor_expected_) {
            cursor_name_.clear();  // gone, or it never came
        }
        if (cursor_index_) {
            cursor_expected_ = false;
        }
    }
    if (!selected_.empty() && final_listing && (change.loaded || model_.error())) {
        // After a (re)load, names that did not come back are gone.
        std::unordered_set<std::string> present;
        for (const fs::Entry& entry : list) {
            if (selected_.contains(entry.name)) {
                present.insert(entry.name);
            }
        }
        selected_ = std::move(present);
    }
    const bool settled = !model_.loading() && (change.loaded || model_.error());
    if (settled) {
        phone_confirmed_ = false;
        ++load_generation_;
    }
    // Not after a filter, which places the cursor itself.
    if ((change.gap || change.loaded) && is_search() && before && cursor_name_.empty() &&
        !list.empty()) {
        set_cursor(change.gap.value_or(*before),
                   selected_.empty() ? SelectMode::replace : SelectMode::keep);
        if (settled && on_load_) {
            on_load_();
        }
        return;
    }
    if (had_cursor || had_selection) {
        selection_changed();
    } else {
        redraw_();
    }
    if (settled && on_load_) {
        on_load_();
    }
}

void Folder::set_cursor(std::optional<std::size_t> index, SelectMode mode) {
    note_pick();
    cursor_expected_ = false;
    const std::vector<fs::Entry>& list = entries();
    if (!index || list.empty()) {
        reveal_ = Reveal::none;
        if (cursor_name_.empty() && selected_.empty()) {
            return;
        }
        cursor_name_.clear();
        cursor_index_.reset();
        anchor_.clear();
        selected_.clear();
        selection_changed();
        return;
    }
    const std::size_t target = std::min(*index, list.size() - 1);
    const std::string& name = list[target].name;
    switch (mode) {
        case SelectMode::replace:
            selected_ = {name};
            anchor_ = name;
            break;
        case SelectMode::extend: {
            const auto anchor = std::ranges::find(list, anchor_, &fs::Entry::name);
            const std::size_t from = anchor != list.end()
                                         ? static_cast<std::size_t>(anchor - list.begin())
                                         : cursor_index_.value_or(target);
            anchor_ = list[from].name;
            selected_.clear();
            for (std::size_t i = std::min(from, target); i <= std::max(from, target); ++i) {
                selected_.insert(list[i].name);
            }
            break;
        }
        case SelectMode::keep:
            break;
        case SelectMode::toggle:
            if (selected_.erase(name) == 0) {
                selected_.insert(name);
            }
            anchor_ = name;
            break;
    }
    cursor_name_ = name;
    cursor_index_ = target;
    reveal_ = Reveal::glide;
    selection_changed();
}

void Folder::press(std::optional<std::size_t> index, SelectMode mode) {
    press_pending_ = false;
    if (index && *index < entries().size() && mode == SelectMode::replace && selected_.size() > 1 &&
        selected_.contains(entries()[*index].name)) {
        set_cursor(index, SelectMode::keep);
        press_pending_ = true;
        return;
    }
    set_cursor(index, mode);
}

void Folder::select_band(const std::vector<std::string>& base, std::span<const std::size_t> rows) {
    note_pick();
    press_pending_ = false;
    std::unordered_set<std::string> chosen{base.begin(), base.end()};
    const std::vector<fs::Entry>& list = entries();
    for (const std::size_t row : rows) {
        if (row < list.size()) {
            chosen.insert(list[row].name);
        }
    }
    if (chosen == selected_) {
        return;
    }
    selected_ = std::move(chosen);
    selection_changed();
}

void Folder::place_cursor(const std::string& name, const std::string& anchor) {
    const std::vector<fs::Entry>& list = entries();
    const auto it = std::ranges::find(list, name, &fs::Entry::name);
    if (it == list.end()) {
        return;
    }
    note_pick();
    press_pending_ = false;
    anchor_ = anchor;
    if (cursor_name_ == name) {
        return;
    }
    cursor_expected_ = false;
    cursor_index_ = static_cast<std::size_t>(it - list.begin());
    cursor_name_ = name;
    selection_changed();
}

void Folder::release_press() {
    if (press_pending_) {
        press_pending_ = false;
        set_cursor(cursor_index_, SelectMode::replace);
    }
}

void Folder::move_cursor(std::ptrdiff_t delta, SelectMode mode) {
    const std::size_t count = entries().size();
    if (count == 0) {
        return;
    }
    if (!cursor_index_) {
        set_cursor(0, mode == SelectMode::keep ? SelectMode::keep : SelectMode::replace);
        return;
    }
    const auto last = static_cast<std::ptrdiff_t>(count) - 1;
    const std::ptrdiff_t target =
        std::clamp(static_cast<std::ptrdiff_t>(*cursor_index_) + delta, std::ptrdiff_t{0}, last);
    set_cursor(static_cast<std::size_t>(target), mode);
}

void Folder::expect_name(std::string name) {
    put_on_name(name);
    if (cursor_index_) {
        return;  // already listed
    }
    cursor_name_ = std::move(name);
    cursor_expected_ = true;
    selected_ = {cursor_name_};
    anchor_ = cursor_name_;
    selection_changed();
}

void Folder::expect_names(const std::vector<std::string>& names) {
    if (names.empty()) {
        return;
    }
    expect_name(names.front());
    // Selected by name: the ones not listed yet are selected when they arrive.
    selected_.insert(names.begin(), names.end());
    selection_changed();
}

void Folder::select_arrived(const std::vector<std::string>& names, PickClock::time_point since) {
    if (!picked_since(since)) {
        expect_names(names);
    }
}

void Folder::select_name(std::string name) {
    note_pick();
    put_on_name(std::move(name));
}

void Folder::put_on_name(std::string name) {
    if (!shows_hidden() && hidden_name(name)) {
        model_.set_filter(false, name);  // asked for by name: shown all the same
    }
    cursor_expected_ = false;
    cursor_name_ = std::move(name);
    cursor_index_.reset();
    const std::vector<fs::Entry>& list = entries();
    const auto it = std::ranges::find(list, cursor_name_, &fs::Entry::name);
    if (it != list.end()) {
        cursor_index_ = static_cast<std::size_t>(it - list.begin());
    } else if (!model_.loading()) {
        cursor_name_.clear();
    }
    selected_.clear();
    if (!cursor_name_.empty()) {
        selected_.insert(cursor_name_);
    }
    anchor_ = cursor_name_;
    reveal_ = Reveal::jump;  // now, or when it lands
    selection_changed();
}

void Folder::select_all() {
    note_pick();
    const std::vector<fs::Entry>& list = entries();
    if (list.empty()) {
        return;
    }
    for (const fs::Entry& entry : list) {
        selected_.insert(entry.name);
    }
    if (!cursor_index_) {
        cursor_index_ = 0;
        cursor_name_ = list.front().name;
        anchor_ = cursor_name_;
    }
    selection_changed();
}

void Folder::invert_selection() {
    note_pick();
    const std::vector<fs::Entry>& list = entries();
    if (list.empty()) {
        return;
    }
    // Names selected but not listed yet (pasted, on their way) count as selected, so they drop out.
    std::unordered_set<std::string> inverted;
    for (const fs::Entry& entry : list) {
        if (!selected_.contains(entry.name)) {
            inverted.insert(entry.name);
        }
    }
    selected_ = std::move(inverted);
    press_pending_ = false;
    if (!cursor_index_) {
        const auto first = std::ranges::find_if(
            list, [this](const fs::Entry& entry) { return selected_.contains(entry.name); });
        if (first != list.end()) {
            cursor_index_ = static_cast<std::size_t>(first - list.begin());
            cursor_name_ = first->name;
            cursor_expected_ = false;
            anchor_ = cursor_name_;
        }
    }
    selection_changed();
}

std::vector<std::size_t> Folder::matching(const std::string& glob) const {
    std::vector<std::size_t> rows;
    if (glob.empty()) {
        return rows;
    }
    const std::vector<fs::Entry>& list = entries();
    for (std::size_t i = 0; i < list.size(); ++i) {
        if (core::glob_match_utf8(glob, list[i].file_name())) {
            rows.push_back(i);
        }
    }
    return rows;
}

void Folder::select_rows(std::span<const std::size_t> rows, bool add) {
    const std::vector<fs::Entry>& list = entries();
    std::unordered_set<std::string> chosen;
    if (add) {
        chosen = selected_;
    }
    std::optional<std::size_t> first;
    bool cursor_in = false;
    for (const std::size_t row : rows) {
        if (row >= list.size()) {
            continue;
        }
        chosen.insert(list[row].name);
        first = first.value_or(row);
        cursor_in = cursor_in || row == cursor_index_;
    }
    if (!first) {
        return;  // nothing matched: the selection stays
    }
    note_pick();
    press_pending_ = false;
    selected_ = std::move(chosen);
    if (!cursor_in) {
        cursor_expected_ = false;
        cursor_index_ = first;
        cursor_name_ = list[*first].name;
        reveal_ = Reveal::jump;
    }
    anchor_ = cursor_name_;
    selection_changed();
}

void Folder::set_show_hidden(bool show, bool keep_cursor) {
    if (show == shows_hidden()) {
        return;
    }
    std::string keep;
    std::string next;  // where the cursor goes when its entry is left out
    if (const fs::Entry* const entry = cursor_entry();
        !show && entry != nullptr && entry->hidden()) {
        if (keep_cursor) {
            keep = entry->name;
        } else {
            next = nearest_shown([](const fs::Entry& candidate) { return !candidate.hidden(); });
        }
    }
    model_.set_filter(show, std::move(keep));
    move_cursor_to(next);
}

void Folder::hold_name(std::string name) {
    if (filtered()) {
        model_.hold(std::move(name));
    }
}

void Folder::release_name(const std::string& name) {
    if (name.empty() || model_.listing().held() != name) {
        return;
    }
    std::string next;
    if (const fs::Entry* const entry = cursor_entry(); entry != nullptr && entry->name == name) {
        next = nearest_shown([&name](const fs::Entry& other) { return other.name != name; });
    }
    model_.hold({});
    if (model_.listing().entries().end() ==
        std::ranges::find(model_.listing().entries(), name, &fs::Entry::name)) {
        move_cursor_to(next);
    }
}

void Folder::set_only(fs::Listing::Only only) {
    std::string next;
    if (const fs::Entry* const entry = cursor_entry(); entry != nullptr && only && !only(*entry)) {
        next = nearest_shown(only);
    }
    model_.set_only(std::move(only));
    move_cursor_to(next);
}

std::string Folder::nearest_shown(const fs::Listing::Only& shown) const {
    const fs::Entry* const entry = cursor_entry();
    if (entry == nullptr) {
        return {};
    }
    const std::vector<fs::Entry>& list = entries();
    const auto at = list.begin() + (entry - list.data());
    if (const auto after = std::find_if(at, list.end(), shown); after != list.end()) {
        return after->name;
    }
    if (const auto before = std::find_if(std::make_reverse_iterator(at), list.rend(), shown);
        before != list.rend()) {
        return before->name;
    }
    return {};
}

void Folder::move_cursor_to(const std::string& next) {
    if (!next.empty()) {
        // The rest of the selection stays; alone, the cursor's entry is selected.
        const std::vector<fs::Entry>& list = entries();
        const auto it = std::ranges::find(list, next, &fs::Entry::name);
        set_cursor(static_cast<std::size_t>(it - list.begin()),
                   selected_.empty() ? SelectMode::replace : SelectMode::keep);
    }
}

void Folder::collapse_selection() {
    selected_.clear();
    if (cursor_index_) {
        selected_.insert(cursor_name_);
        anchor_ = cursor_name_;
    }
    selection_changed();
}

fs::MimeId Folder::mime_of(const fs::Entry& entry) const {
    if (entry.mime != fs::kUnknownMime) {
        return entry.mime;
    }
    const auto it = sniffed_.find(entry.name);
    return it == sniffed_.end() ? fs::kUnknownMime : it->second;
}

bool Folder::type_runs(const fs::Entry& entry) const {
    if (entry.kind != fs::EntryKind::file) {
        return false;
    }
    const fs::MimeId type = mime_of(entry);
    if (type == fs::kUnknownMime) {
        return true;
    }
    constexpr std::array<std::string_view, 2> running_types{"application/x-executable",
                                                            "application/x-sharedlib"};
    return std::ranges::any_of(running_types, [&](std::string_view name) {
        const fs::MimeId parent = mime_->find(name);
        return parent != fs::kUnknownMime && mime_->is_a(type, parent);
    });
}

bool Folder::runs_as_program(const fs::Entry& entry) const {
    return (entry.mode & S_IXUSR) != 0 && !is_trash() && !is_archive() && type_runs(entry);
}

std::filesystem::path Folder::path_of(const fs::Entry& entry) const {
    if (const fs::TrashedItem* const item = model_.trashed(entry.name)) {
        return item->path;
    }
    return base() / entry.name;
}

std::string Folder::place_of(const fs::Entry& entry) const {
    std::string place = base().filename().string();
    if (const std::size_t slash = entry.name.rfind('/'); slash != std::string::npos) {
        place += '/' + entry.name.substr(0, slash);
    }
    return place.empty() ? base().string() : place;
}

void Folder::sniff(std::size_t first, std::size_t last) {
    const std::vector<fs::Entry>& list = entries();
    // Each entry with where it really is (the trash folder's are elsewhere).
    std::vector<std::pair<fs::Entry, std::filesystem::path>> batch;
    for (std::size_t i = first; i < std::min(last, list.size()) && batch.size() < kMaxSniffBatch;
         ++i) {
        const fs::Entry& entry = list[i];
        if (entry.mime == fs::kUnknownMime && !sniffed_.contains(entry.name) &&
            !sniffing_.contains(entry.name)) {
            sniffing_.insert(entry.name);
            batch.emplace_back(entry, path_of(entry));
        }
    }
    if (batch.empty()) {
        return;
    }
    pool_.submit(
        core::Priority::visible,
        [mime = mime_, batch](const core::CancelToken& token) {
            std::vector<std::pair<std::string, fs::MimeId>> types;
            types.reserve(batch.size());
            for (const auto& [entry, path] : batch) {
                if (token.cancelled()) {
                    break;
                }
                fs::Entry real = entry;
                real.name = path.filename().string();
                types.emplace_back(entry.name, mime->detect(path.parent_path(), real));
            }
            return types;
        },
        [this, alive = alive_](std::vector<std::pair<std::string, fs::MimeId>> types) {
            if (!*alive) {
                return;  // the folder was closed
            }
            for (auto& [name, type] : types) {
                sniffing_.erase(name);
                sniffed_[std::move(name)] = type;
            }
            redraw_();
        });
}

Above above(const std::filesystem::path& path) {
    if (fs::is_search(path)) {
        return {.folder = fs::search_place(path).root, .child = {}};
    }
    std::filesystem::path parent = path.parent_path();
    if (parent == path || path.filename().empty()) {
        return {};
    }
    return {.folder = std::move(parent), .child = path.filename().string()};
}

fs::SortKey shown_sort(const fs::SortOrder& order, const Folder* folder) {
    const bool results = folder != nullptr && folder->is_search();
    return order.key == fs::SortKey::folder && !results ? fs::SortKey::name : order.key;
}

std::string name_glob(std::string_view typed) {
    if (typed.empty()) {
        return {};
    }
    if (typed.find_first_of("*?[") != std::string_view::npos) {
        return std::string{typed};
    }
    return std::format("*{}*", typed);
}

}  // namespace nordend::views
