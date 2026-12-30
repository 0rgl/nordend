#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "nordend/core/event_loop.hpp"
#include "nordend/core/worker_pool.hpp"
#include "nordend/fs/directory_model.hpp"
#include "nordend/fs/directory_watcher.hpp"
#include "nordend/fs/mime.hpp"

namespace nordend::views {

// How moving the cursor changes the selection.
enum class SelectMode : std::uint8_t {
    replace,  // select only the new entry (plain click, arrows)
    extend,   // select from the anchor to the new entry (Shift)
    keep,     // leave the selection as it is (Ctrl+arrows)
    toggle,   // add or remove the new entry, which becomes the anchor (Ctrl+click)
};

// What a selection holds (the info pane's summary).
struct SelectionSummary {
    std::size_t folders{0};
    std::size_t files{0};    // everything that is not a folder
    std::uint64_t bytes{0};  // sizes of the files; folders are not counted
};

// One directory as the views see it: its listing, a cursor and a selection, and the types of its
// entries sniffed so far. It does not draw: a column or the grid shows it, and switching between
// them hands the same Folder over, so cursor and selection stay.
//
// The cursor is the entry the keyboard is on; the selection is a set of entries, usually just the
// cursor's. Both are kept by name, so they follow their entries when rows move or are renamed,
// and lose them when they are deleted. The cursor can name an entry that has not been loaded yet
// (pending): it lands when the entry arrives, or is dropped when the load ends without it.
//
// Where the cursor sits on screen is the view's business: a Folder only says, through
// take_reveal(), that the cursor moved and how the view should bring it into sight.
//
// Loop thread only. Must not outlive the loop, pool or watcher.
class Folder {
public:
    // How the view should bring the cursor into sight at its next draw.
    enum class Reveal : std::uint8_t {
        none,
        glide,  // moved by the user: just enough to show it, animated
        jump,   // landed or asked for by name: centered, at once
    };

    // redraw runs when anything shown changes. show_hidden: dotfiles are listed. only: what a
    // file chooser lists (empty: everything).
    Folder(core::EventLoop& loop, core::WorkerPool& pool, fs::DirectoryWatcher& watcher,
           std::shared_ptr<const fs::MimeDatabase> mime, std::filesystem::path directory,
           std::function<void()> redraw, bool show_hidden = true, fs::Listing::Only only = {},
           std::filesystem::path mount_table = "/proc/self/mountinfo", fs::SortOrder order = {});

    ~Folder();

    Folder(const Folder&) = delete;
    Folder& operator=(const Folder&) = delete;
    Folder(Folder&&) = delete;
    Folder& operator=(Folder&&) = delete;

    // changed runs when the cursor or the selection changes, lands, loses its entry, or that
    // entry changes. One handler: the view that owns the Folder's place sets it.
    void set_changed_handler(std::function<void()> changed) { changed_ = std::move(changed); }

    // Called from ~Folder() with the total entry count (shown + hidden) just before the listing
    // is freed, so the browser can schedule an idle heap trim after leaving a large folder.
    void set_destroy_handler(std::function<void(std::size_t)> on_destroy) {
        on_destroy_ = std::move(on_destroy);
    }

    // Called when a directory load finishes or fails, so the browser can probe a phone/camera.
    void set_load_handler(std::function<void()> on_load) { on_load_ = std::move(on_load); }

    [[nodiscard]] const std::filesystem::path& path() const noexcept { return model_.path(); }

    [[nodiscard]] const fs::DirectoryModel& model() const noexcept { return model_; }

    // What the entries' names are below: path(), or the folder searched.
    [[nodiscard]] const std::filesystem::path& base() const noexcept {
        return is_search() ? model_.search().root : path();
    }

    // Where entry really is: base() / name, or in the trash folder its place in a trash.
    [[nodiscard]] std::filesystem::path path_of(const fs::Entry& entry) const;

    // The trash folder (fs::trash_path()): nothing is made, pasted or renamed in it.
    [[nodiscard]] bool is_trash() const noexcept { return model_.is_trash(); }

    // Find Files results (fs::search_path()): files of many folders, so nothing is made, pasted
    // or dropped here.
    [[nodiscard]] bool is_search() const noexcept { return model_.is_search(); }

    // In search results, the folder a result is in, from the searched one: "Photos/Trip".
    [[nodiscard]] std::string place_of(const fs::Entry& entry) const;

    // Reloads the directory listing (or re-runs search results).
    void reload() {
        phone_confirmed_ = false;
        ++load_generation_;
        model_.reload();
    }

    void mark_disconnected(std::string problem) { model_.mark_disconnected(std::move(problem)); }

    void recheck(const std::vector<std::filesystem::path>& changed,
                 const std::vector<fs::PlacedItem>& renamed) {
        model_.recheck(changed, renamed);
    }

    // A folder inside an archive (0.9.0): read-only.
    [[nodiscard]] bool is_archive() const noexcept { return model_.is_archive(); }

    // The user can create or rename entries in this folder (checked on a worker).
    [[nodiscard]] bool is_writable() const noexcept { return model_.is_writable(); }

    [[nodiscard]] bool is_phone() const noexcept { return model_.is_phone(); }

    [[nodiscard]] bool is_phone_root() const noexcept { return model_.is_phone_root(); }

    [[nodiscard]] bool is_gvfs_share() const noexcept { return model_.is_gvfs_share(); }

    // True once the phone answered a presence probe after the last load, allowing the unlock hint.
    [[nodiscard]] bool phone_confirmed() const noexcept { return phone_confirmed_; }

    void set_phone_confirmed(bool confirmed) {
        if (phone_confirmed_ != confirmed) {
            phone_confirmed_ = confirmed;
            redraw_();
        }
    }

    [[nodiscard]] std::uint64_t load_generation() const noexcept { return load_generation_; }

    [[nodiscard]] const std::vector<fs::Entry>& entries() const noexcept {
        return model_.listing().entries();
    }

    // The order of the entries, the same in every view that shows this folder.
    [[nodiscard]] const fs::SortOrder& order() const noexcept { return model_.listing().order(); }

    // Sorts the entries again; the cursor and the selection stay on theirs, and the view jumps
    // to the cursor.
    void set_order(const fs::SortOrder& order);

    // The entry under the cursor; nullptr when there is none or it is still pending.
    [[nodiscard]] const fs::Entry* cursor_entry() const;

    [[nodiscard]] std::optional<std::size_t> cursor() const noexcept { return cursor_index_; }

    // A cursor was asked for by name and its entry has not arrived yet.
    [[nodiscard]] bool cursor_pending() const noexcept {
        return !cursor_name_.empty() && !cursor_index_;
    }

    // Puts the cursor on an entry (clamped) and updates the selection as mode says. nullopt
    // removes the cursor and clears the selection.
    void set_cursor(std::optional<std::size_t> index, SelectMode mode = SelectMode::replace);

    // A click with mode at index: as set_cursor, except that a plain click on an entry selected
    // with others keeps them selected until release_press(), so the press can drag them all.
    void press(std::optional<std::size_t> index, SelectMode mode);

    // The button went up where it went down: the selection becomes the pressed entry alone, if
    // a press left that for later.
    void release_press();

    // A drag took the press: the selection stays as it is.
    void forget_press() noexcept { press_pending_ = false; }

    // A rubber band: the selection becomes base and the entries at rows (indices), the cursor
    // stays where it is.
    void select_band(const std::vector<std::string>& base, std::span<const std::size_t> rows);

    // The cursor goes to the entry called name and the anchor for Shift to the one called anchor,
    // the selection staying as it is, without scrolling (a rubber band let go).
    void place_cursor(const std::string& name, const std::string& anchor);

    // Moves the cursor by delta entries (to the first entry when there is none).
    void move_cursor(std::ptrdiff_t delta, SelectMode mode = SelectMode::replace);

    // Puts the cursor on the entry called name and selects it, now or when it arrives.
    void select_name(std::string name);

    // The same for an entry Nordend has just made: it is not listed yet, and the cursor waits for
    // the watcher to report it (instead of giving up at the next change), until it lands or the
    // cursor is moved.
    void expect_name(std::string name);

    // The same for several (pasted files): the cursor on the first, all of them selected.
    void expect_names(const std::vector<std::string>& names);

    using PickClock = std::chrono::steady_clock;

    // The same for what an operation started at since brought here, unless the cursor or the
    // selection was moved meanwhile: a key pressed then is meant for what was chosen.
    void select_arrived(const std::vector<std::string>& names, PickClock::time_point since);

    [[nodiscard]] bool picked_since(PickClock::time_point time) const { return picked_at_ > time; }

    void select_all();

    // The entries shown that are not selected become the selection (Ctrl+Shift+I). The cursor
    // stays; with none, or one waiting for its entry, it goes to the first entry selected.
    void invert_selection();

    // The entries shown whose names match glob (fnmatch(3), case aside, as the file chooser's
    // filters), as indices in listing order.
    [[nodiscard]] std::vector<std::size_t> matching(const std::string& glob) const;

    // The entries at rows (indices in listing order) become the selection, or are added to it
    // with add. The cursor stays on its entry if that is one of them, else it goes to the first;
    // a Shift range starts there.
    void select_rows(std::span<const std::size_t> rows, bool add);

    // Lists the hidden entries (dotfiles) or leaves them out; left out, they leave the selection.
    // A cursor on one moves to the nearest entry shown (after it, else before), unless
    // keep_cursor: then that entry stays (the way to a folder opened further on). An entry the
    // cursor is put on by name (select_name, expect_name) is shown even when hidden.
    void set_show_hidden(bool show, bool keep_cursor = false);

    [[nodiscard]] bool shows_hidden() const noexcept { return model_.listing().shows_hidden(); }

    // Lists only what `only` passes (a file chooser's filter; empty: everything). A cursor on an
    // entry left out moves to the nearest one shown, as with set_show_hidden.
    void set_only(fs::Listing::Only only);

    // A file chooser's filter is in use: hidden_count() counts what it leaves out too.
    [[nodiscard]] bool filtered() const noexcept { return model_.listing().has_only(); }

    // While being named, the entry called name is shown whatever the chooser's filter says (a new
    // file it would leave out), until release_name(name).
    void hold_name(std::string name);
    void release_name(const std::string& name);

    // The entries left out.
    [[nodiscard]] std::size_t hidden_count() const noexcept {
        return model_.listing().hidden().size();
    }

    // Back to the cursor's entry alone (Escape).
    void collapse_selection();

    [[nodiscard]] std::size_t selected_count() const noexcept { return selected_.size(); }

    [[nodiscard]] bool is_selected(const std::string& name) const {
        return selected_.contains(name);
    }

    // The selected names, in listing order.
    [[nodiscard]] std::vector<std::string> selected_names() const;

    // The entry under the cursor when it is the whole selection; nullptr otherwise.
    [[nodiscard]] const fs::Entry* single_selection() const;

    [[nodiscard]] const SelectionSummary& summary() const;

    // How the view should show the cursor, once: the request is cleared.
    [[nodiscard]] Reveal take_reveal() noexcept;

    // Asks the view to jump to the cursor at its next draw (a view that starts showing it).
    void request_jump() noexcept { reveal_ = Reveal::jump; }

    // The entry's type: from the name, else sniffed from the content, else unknown (yet).
    [[nodiscard]] fs::MimeId mime_of(const fs::Entry& entry) const;

    [[nodiscard]] const fs::MimeDatabase& mime() const noexcept { return *mime_; }

    [[nodiscard]] const std::shared_ptr<const fs::MimeDatabase>& shared_mime() const noexcept {
        return mime_;
    }

    // The entry is a regular file of a type that runs: a program, an AppImage, a script
    // (application/x-executable and its kin, application/x-sharedlib), or a type not known yet.
    [[nodiscard]] bool type_runs(const fs::Entry& entry) const;

    // The entry may run as a program: type_runs, and its owner's execute bit is set. Never in
    // the trash. The views mark it with a dot on its icon (issue #17).
    [[nodiscard]] bool runs_as_program(const fs::Entry& entry) const;

    // Sniffs the types of entries [first, last) that the name does not decide, on a worker (the
    // view asks for what it shows).
    void sniff(std::size_t first, std::size_t last);

private:
    // The entry nearest the cursor's (after it, else before) that shown passes; empty if none.
    [[nodiscard]] std::string nearest_shown(const fs::Listing::Only& shown) const;
    // The cursor onto next (when not empty), the rest of the selection kept.
    void move_cursor_to(const std::string& next);

    // select_name(), without counting as a choice of the user's.
    void put_on_name(std::string name);

    void note_pick() { picked_at_ = PickClock::now(); }

    void on_change(const fs::ModelChange& change);
    void selection_changed();

    core::WorkerPool& pool_;
    std::shared_ptr<const fs::MimeDatabase> mime_;
    std::function<void()> redraw_;
    std::function<void()> changed_;
    std::function<void(std::size_t)> on_destroy_;
    std::function<void()> on_load_;
    fs::DirectoryModel model_;
    bool phone_confirmed_{false};
    std::uint64_t load_generation_{0};

    std::string cursor_name_;                  // empty: no cursor
    std::optional<std::size_t> cursor_index_;  // nullopt while pending
    bool cursor_expected_{false};              // pending on an entry Nordend made
    PickClock::time_point picked_at_;          // the user last moved the cursor or the selection
    bool press_pending_{false};                // release_press() selects the cursor's alone
    Reveal reveal_{Reveal::none};
    std::unordered_set<std::string> selected_;
    std::string anchor_;                               // where a Shift range starts
    mutable std::optional<SelectionSummary> summary_;  // computed on demand

    // Types sniffed from content, by name.
    std::unordered_map<std::string, fs::MimeId> sniffed_;
    std::unordered_set<std::string> sniffing_;
    // False once destroyed: sniff results still on their way find out here.
    std::shared_ptr<bool> alive_{std::make_shared<bool>(true)};
};

// The folder above path and the entry in it to put the cursor on; no folder at the top. Above
// search results is the folder searched.
struct Above {
    std::filesystem::path folder;
    std::string child;
};

[[nodiscard]] Above above(const std::filesystem::path& path);

// Outside search results, sorting by folder is by name.
[[nodiscard]] fs::SortKey shown_sort(const fs::SortOrder& order, const Folder* folder);

// The glob for what is typed to select by name (Ctrl+S): as typed when it has a wildcard (*, ? or
// [), else the text anywhere in a name ("ORF" is "*ORF*"). Empty when nothing is typed.
[[nodiscard]] std::string name_glob(std::string_view typed);

}  // namespace nordend::views
