#pragma once

#include <chrono>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "nordend/core/config.hpp"
#include "nordend/core/event_loop.hpp"
#include "nordend/core/i18n.hpp"
#include "nordend/core/memory.hpp"
#include "nordend/core/worker_pool.hpp"
#include "nordend/fs/batch_rename.hpp"
#include "nordend/fs/directory_model.hpp"
#include "nordend/fs/directory_watcher.hpp"
#include "nordend/fs/file_filter.hpp"
#include "nordend/fs/mime.hpp"
#include "nordend/fs/operations.hpp"
#include "nordend/fs/places.hpp"
#include "nordend/fs/scripts.hpp"
#include "nordend/fs/transfer_queue.hpp"
#include "nordend/fs/undo_batch.hpp"
#include "nordend/theme/palette.hpp"
#include "nordend/ui/clipboard.hpp"
#include "nordend/ui/geometry.hpp"
#include "nordend/ui/icons.hpp"
#include "nordend/ui/renderer.hpp"
#include "nordend/ui/scroller.hpp"
#include "nordend/ui/seat.hpp"
#include "nordend/views/actions.hpp"
#include "nordend/views/breadcrumb.hpp"
#include "nordend/views/column_view.hpp"
#include "nordend/views/command_palette.hpp"
#include "nordend/views/confirm_dialog.hpp"
#include "nordend/views/conflict_dialog.hpp"
#include "nordend/views/context_menu.hpp"
#include "nordend/views/cut_marks.hpp"
#include "nordend/views/details_view.hpp"
#include "nordend/views/disk_usage_panel.hpp"
#include "nordend/views/drop_mark.hpp"
#include "nordend/views/file_clipboard.hpp"
#include "nordend/views/file_finder.hpp"
#include "nordend/views/grid_view.hpp"
#include "nordend/views/info_pane.hpp"
#include "nordend/views/name_editor.hpp"
#include "nordend/views/network_auth_card.hpp"
#include "nordend/views/operations_panel.hpp"
#include "nordend/views/pane.hpp"
#include "nordend/views/passphrase_card.hpp"
#include "nordend/views/path_entry.hpp"
#include "nordend/views/pick_bar.hpp"
#include "nordend/views/quick_look.hpp"
#include "nordend/views/rename_panel.hpp"
#include "nordend/views/settings_panel.hpp"
#include "nordend/views/shortcuts.hpp"
#include "nordend/views/shortcuts_overlay.hpp"
#include "nordend/views/sidebar.hpp"
#include "nordend/views/state.hpp"
#include "nordend/views/status_bar.hpp"
#include "nordend/views/tab_bar.hpp"
#include "nordend/views/thumbnails.hpp"
#include "nordend/views/type_ahead.hpp"
#include "nordend/views/undo.hpp"

namespace nordend::views {

// The window's content: the column view, the grid or the details table, one at a time, and Quick
// Look over them (Space opens it on the entry under the cursor; Space, Escape or a click close it;
// the other keys move the view underneath). Ctrl+1 shows the columns, Ctrl+2 the grid, Ctrl+3
// the details. The info pane shows what is selected in all three: after the last column, at the
// right of the grid and the details, where Ctrl+I shows or hides it. The grid and the details show
// the folder of the focused column, and the columns come back with that folder focused: the same
// folder object passes between them, so the cursor, the selection and the types sniffed so far
// stay. Above the view, the breadcrumb shows the folder's path, every step a way up. The sidebar at
// the left lists the places (set_places); Ctrl+B shows or hides it, F6 moves the keyboard into it
// and back, and a place chosen there opens in the view shown. Enter or a double click on a file
// hands the selected files to the open handler (their default applications); on a folder, the
// view goes into it. F2 renames the entry under the cursor in place, Ctrl+Shift+N makes a new
// folder and edits its name; both on a worker, never replacing anything. Ctrl+C and Ctrl+X take
// the selection (cut entries fade until pasted; Escape keeps them), Ctrl+V copies or moves it
// into the folder shown, on the transfer thread, with progress in the status bar and a question
// on a card for every name taken. Delete moves the selection to the trash (freedesktop), on the
// same thread; the cursor goes on to the entry after it. Shift+Delete (Delete in the trash folder)
// deletes it for good and "Empty Trash" empties every trash, after a card that says how much goes.
// A right click (or the Menu key, Shift+F10)
// opens a context menu with the same actions, "Open With" and "New File". Alt+Left and Alt+Right
// (the mouse's back and forward buttons) go through the folders opened, Ctrl+H shows the hidden
// files. Entries are dragged out of any view (to Nordend or another program, which only copies
// them) and dropped onto a folder, a view, a step of the breadcrumb or a place of the sidebar.
//
// Drag and drop as the app connects it (Wayland's wl_data_device); tests give a fake. Without it
// nothing is dragged out and nothing dropped in.
struct DragAndDrop {
    using Format = SystemClipboard::Format;
    using Done = SystemClipboard::Done;

    // Starts dragging these formats from the button press still held; the app shows
    // Browser::draw_drag_icon() under the pointer.
    std::function<void(std::vector<Format> formats)> start;
    // Ends Nordend's drag without a drop (Escape).
    std::function<void()> cancel;
    // The drag over the window: its types, the actions its source allows (ui::kDndCopy,
    // ui::kDndMove) and the one agreed for the drop.
    std::function<std::vector<std::string>()> types;
    std::function<std::uint32_t()> source_actions;
    std::function<std::uint32_t()> action;
    // Where the pointer is: type taken (nullopt: nothing), with actions, preferred first.
    std::function<void(std::optional<std::string> type, std::uint32_t actions,
                       std::uint32_t preferred)>
        accept;
    // After the drop numbered drop (ui::DropEvent::drop): reads one type of it, or gives a
    // non-blocking pipe it comes through (-1: none), the caller's to close; then it is done,
    // taken (as the agreed action says) or let go.
    std::function<void(std::uint64_t drop, std::string type, Done done)> read;
    std::function<int(std::uint64_t drop, std::string type)> receive;
    std::function<void(std::uint64_t drop, bool taken)> finish;
    // The modifiers held now (Ctrl copies, Shift moves).
    std::function<ui::Modifiers()> modifiers;
};

// Disks as the app connects them (udisks2); tests give a fake. Without it nothing is mounted,
// unmounted or ejected from Nordend.
struct Devices {
    using Done = std::function<void(const std::string& error)>;  // empty: it worked
    using Mounted =
        std::function<void(const std::filesystem::path& where, const std::string& error)>;

    std::function<void(const std::string& volume, Mounted done)> mount;
    std::function<void(const std::string& volume, Done done)> unmount;
    // Every file system on the volume's drive unmounted, then the drive powered off.
    std::function<void(const std::string& volume, Done done)> eject;
    // A disc image (.iso) mounted read-only; done gets its folder.
    std::function<void(const std::filesystem::path& image, Mounted done)> mount_image;
    // Done gets the volume to mount. The passphrase is only valid during the call.
    using Unlocked = std::function<void(const std::string& volume, const std::string& error)>;
    std::function<void(const std::string& volume, std::string_view passphrase, Unlocked done)>
        unlock{};  // NOLINT(readability-redundant-member-init): GCC wants one
    // A LUKS volume (Place::Disk::encrypted) unmounted, then locked.
    std::function<void(const std::string& encrypted, Done done)>
        lock{};  // NOLINT(readability-redundant-member-init): as unlock
};

// Network shares as the app connects them (gvfs); tests give a fake.
struct NetworkShares {
    using MountId = std::uint64_t;

    enum class ErrorKind : std::uint8_t {
        none = 0,
        invalid_uri,
        no_gvfs,
        no_backend,
        no_fuse,
        timeout,
        auth_failed,
        cancelled,
        busy,
        other,
    };

    struct Error {
        ErrorKind kind{ErrorKind::none};
        std::string message{};  // NOLINT(readability-redundant-member-init)
    };

    struct MountedShare {
        std::filesystem::path mount_point{};  // NOLINT(readability-redundant-member-init)
        std::string label{};                  // NOLINT(readability-redundant-member-init)
        bool is_device{false};
    };

    using AnswerPassword =
        std::function<bool(const NetworkAuthCard::PasswordReply& reply, bool aborted)>;
    using AnswerChoice = std::function<bool(std::size_t choice, bool aborted)>;

    struct MountCallbacks {
        std::function<void(const NetworkAuthCard::PasswordRequest& prompt, AnswerPassword answer)>
            on_password;
        std::function<void(const NetworkAuthCard::QuestionRequest& prompt, AnswerChoice answer)>
            on_question;
    };

    using Mounted = std::function<void(const std::filesystem::path& folder, const Error& error)>;
    using Done = std::function<void(const Error& error)>;

    std::function<MountId(std::string_view uri, MountCallbacks callbacks, Mounted done)> mount;
    std::function<void(MountId id)> cancel_mount;
    std::function<void(const std::string& dbus_id, const std::string& object_path, Done done)>
        unmount;
    // Gives the places again, with_typed_shares() among them.
    std::function<void()> refresh{};  // NOLINT(readability-redundant-member-init): left out
    // Currently mounted gvfs shares, independent of which bookmarks are in the sidebar.
    std::function<std::vector<MountedShare>()>
        mounted_shares{};  // NOLINT(readability-redundant-member-init)
    // Direct upload for WebDAV shares (gvfs Push), wired to TransferQueue.
    fs::TransferCallbacks::Upload upload{};  // NOLINT(readability-redundant-member-init)
    // Cancelled or timed-out remote uploads still being removed in the background.
    std::function<std::size_t()> pending_cleanups{};  // NOLINT(readability-redundant-member-init)
    std::function<void()> abandon_cleanups{};         // NOLINT(readability-redundant-member-init)
    std::function<void(std::function<void()>)>
        set_cleanups_changed{};  // NOLINT(readability-redundant-member-init)
    // Immediate USB presence check for a path on a mounted gvfs phone or camera.
    std::function<bool(const std::filesystem::path& path, std::function<void(bool present)> done)>
        probe_phone{};  // NOLINT(readability-redundant-member-init)

    // Marks shares containing these paths so they stay connected when the last window closes.
    std::function<void(std::span<const std::filesystem::path>)>
        keep_paths{};  // NOLINT(readability-redundant-member-init)
};

// A file Enter mounts instead of opening: an .iso (its type and the type's older names).
[[nodiscard]] bool is_disc_image(std::string_view mime);

// Loop thread only. Must not outlive the loop, pool or watcher.
class Browser {
public:
    using Clock = ui::Scroller::Clock;

    using Mode = ViewMode;

    // thumbnails: the cache the grid takes its thumbnails from; nullptr shows icons only.
    Browser(core::EventLoop& loop, core::WorkerPool& pool, fs::DirectoryWatcher& watcher,
            std::shared_ptr<const fs::MimeDatabase> mime, std::function<void()> redraw,
            std::function<void(ui::CursorShape)> set_cursor,
            std::shared_ptr<const thumbs::Cache> thumbnails = nullptr);
    ~Browser();

    Browser(const Browser&) = delete;
    Browser& operator=(const Browser&) = delete;
    Browser(Browser&&) = delete;
    Browser& operator=(Browser&&) = delete;

    // directory, no cursor, in the current mode.
    void open(const std::filesystem::path& directory);

    // folder in the current mode with the cursor on child (a name; empty: none), as when going
    // up: the columns focus the column showing folder when there is one.
    void go_to(const std::filesystem::path& folder, const std::string& child);

    // The columns from root down to target (see ColumnView::reveal); switches to the columns.
    void reveal(const std::filesystem::path& root, const std::filesystem::path& target);

    // "Show in Folder" (nordend --reveal, issue #16): each item's folder, the items selected and
    // the cursor on the first; the first folder in the tab shown, each other one in a tab of its
    // own after it, in the order of the items. An item that is a folder is shown in its parent
    // (as the specification says); a folder that is gone is left out. details: the info pane
    // shown, "More details" open (ShowItemProperties). Shown once the folders have been looked at
    // off the window's thread.
    void show_items(const std::vector<std::filesystem::path>& items, bool details,
                    bool first_tab = false);

    void set_mode(Mode mode);

    // A view chosen (Ctrl+1, 2, 3, the status bar's buttons): with [view] per_folder it is
    // remembered for the folder shown as well.
    void choose_mode(Mode mode);

    // [view] per_folder (issue #64): a view or an order chosen in a folder is remembered for it,
    // and comes back whenever it is opened (in the columns, not while walking through them);
    // other folders take the ones chosen last. Off: one order for the window, a view per tab.
    void set_per_folder(bool on);

    void set_alternate_rows(bool on);

    // [view] split_view: tabs opened from now on have two panes; those open stay as they are.
    void set_split_new_tabs(bool on) noexcept { split_new_tabs_ = on; }

    // The same for the tab a window starts with.
    void split_first_tab();

    [[nodiscard]] bool per_folder() const noexcept { return per_folder_; }

    // The folder shown has a view of its own (per_folder).
    [[nodiscard]] bool has_folder_view() const;

    // The folder shown back to the views chosen last ("Forget This Folder's View").
    void forget_folder_view();

    using Step = HistoryStep;

    static constexpr std::size_t kHistorySize = 100;

    // Alt+Left, Alt+Right and the mouse's side buttons: the folder opened before this one, or
    // after it, with the cursor where it was. Every folder the keyboard goes into is a step
    // (in the columns, the focused column's); opening one after going back drops the steps
    // ahead. A folder that no longer exists is left out of the history, with a message.
    void back();
    void forward();

    [[nodiscard]] const std::vector<Step>& history() const noexcept { return pane().history; }

    // Nordend's own header (ROADMAP 3⅞): the sidebar runs to the window's top, the path row is
    // the header, with back and forward before the path and reserve logical pixels kept free at
    // its right for the window's buttons. nullopt: the path row under the compositor's title bar,
    // back and forward still first.
    void set_window_header(std::optional<float> reserve);

    // Where a press moves the window, as last drawn: the header's free space and the top of the
    // sidebar. Never while a menu, a dialog or Quick Look is open.
    [[nodiscard]] bool window_drag_at(float x, float y) const;

    // Where history() is now.
    [[nodiscard]] std::size_t history_index() const noexcept { return pane().here; }

    // Ctrl+H: dotfiles listed in every view, or left out (at start). Left out, they leave the
    // selection, so nothing acts on what is not seen, and the cursor moves off them; the hidden
    // folders on the way to the one shown stay.
    void set_show_hidden(bool show);

    [[nodiscard]] bool shows_hidden() const noexcept { return show_hidden_; }

    // The window's order, the same in every view and every folder they show.
    void set_sort(fs::SortKey key, bool descending);

    // An order chosen (the context menu's "Sort By", a click on a title of the details, Ctrl+K):
    // the window's, or with per_folder the folder shown's and the one chosen last.
    void choose_sort(fs::SortKey key, bool descending);

    // The tab shown's lists' rows (columns and details) and grid cells: Ctrl+plus/minus/0,
    // Ctrl+wheel (ROADMAP 8.1), each tab its own; a new tab takes the one it comes from. Indexes
    // into kListSizes and kGridIconSizes.
    void set_list_size(std::size_t index);
    void set_grid_size(std::size_t index);
    // The index of a grid icon size in pixels (the usual one when it is not one of them).
    [[nodiscard]] static std::size_t grid_index(std::int32_t pixels);

    [[nodiscard]] const fs::SortOrder& sort_order() const noexcept {
        return pane().details.order();
    }

    [[nodiscard]] Mode mode() const noexcept { return pane().mode; }

    // The info pane in the grid and the details, one setting for both (shown at start); the
    // columns always show it.
    void set_info_visible(bool visible);

    [[nodiscard]] bool info_visible() const noexcept { return info_visible_; }

    // Whether the info pane has room, shown or not.
    [[nodiscard]] bool info_fits() const;

    // The sidebar (shown at start; left out when the window is too narrow for it).
    void set_sidebar_visible(bool visible);

    // The pointer's shape over a window point, as last drawn: a hand over what a click acts on
    // (buttons, the path's crumbs, an eject icon, "More details"), the text cursor over a name
    // being edited, the arrow elsewhere. The resize arrows are the views' own.
    [[nodiscard]] ui::CursorShape cursor_at(float x, float y) const;

    // What is remembered from one start to the next (ROADMAP 7.5a); the window's part is main's.
    [[nodiscard]] State state() const;
    // Before open(): the view comes up in the remembered mode; afterwards, as if chosen.
    void apply(const State& state);

    // Where restore_tabs() goes when every tab it brought back turns out gone; opened() is told
    // then, as no tab was kept.
    struct StartFolder {
        std::filesystem::path folder;
        std::function<void()> opened;
    };

    // At a start without a folder, after apply() and instead of open(): the tabs as they were
    // left (State::tabs), the one shown then shown again. A tab whose folder is gone meanwhile
    // closes once that is known (looked at off the window's thread); the last one left opens
    // start instead. false with no tab to bring back: open() the start folder then.
    bool restore_tabs(const std::vector<State::Tab>& tabs, std::size_t shown,
                      const StartFolder& start);

    [[nodiscard]] bool sidebar_visible() const noexcept { return sidebar_visible_; }

    // What the sidebar lists.
    void set_places(std::vector<fs::Place> places);

    // A folder tree under the sidebar's places ([sidebar] tree); off lets every level go.
    void set_sidebar_tree(bool on);

    // The places and drives the sidebar hides and puts first ([sidebar] places_order...). The
    // palette's "Go to" still offers the hidden ones.
    void set_sidebar_rules(fs::SidebarRules rules);

    // Opens files (directory's entries, never folders, types filled in where known). Without
    // one, Enter on a file does nothing.
    using OpenHandler =
        std::function<void(const std::filesystem::path& directory, std::vector<fs::Entry> files)>;

    void set_open_handler(OpenHandler open) { open_ = std::move(open); }

    // An application "Open With" offers.
    struct AppChoice {
        std::string id;
        std::string name;
        bool is_default{false};
    };

    // The detected canonical MIME type for an entry together with its candidate applications.
    struct AppChoices {
        std::string mime;
        std::vector<AppChoice> apps;
    };

    // The applications for entry, handed to done later on the loop thread; and opening files
    // with one of them. Without them the menu has no "Open With".
    using ChoicesHandler =
        std::function<void(const std::filesystem::path& directory, fs::Entry entry,
                           std::function<void(AppChoices)> done)>;
    using OpenWithHandler = std::function<void(const std::filesystem::path& directory,
                                               std::vector<fs::Entry> files, std::string app_id)>;
    using SetDefaultHandler = std::function<void(std::string mime, std::string app_id)>;

    void set_open_with_handlers(ChoicesHandler choices, OpenWithHandler open_with) {
        choices_ = std::move(choices);
        open_with_ = std::move(open_with);
    }

    // Sets app_id as the default application for entry's type. Without one, "Set Default
    // Application…" is not offered.
    void set_default_app_handler(SetDefaultHandler set_default) {
        set_default_ = std::move(set_default);
    }

    // The settings panel's files; without them (the file chooser) it is not offered.
    void set_settings(SettingsHooks hooks);

    // config.toml or settings.toml changed: the open panel shows them again.
    void refresh_settings() { settings_.refresh(); }

    // Quitting: the panel hands over the steps it still holds back.
    void close_settings() { settings_.close(); }

    // Opens a terminal in a folder (F4, "Open in Terminal"). Without one, neither is there.
    using TerminalHandler = std::function<void(const std::filesystem::path& directory)>;

    void set_terminal_handler(TerminalHandler terminal) { terminal_ = std::move(terminal); }

    // config.toml's actions ([[action]]) in the context menu, each where its filters fit the
    // selection (on the folder's empty space: those with background); run(action, files,
    // folder shown) starts one. Without a handler, none.
    using ActionHandler = std::function<void(const core::Config::Action& action,
                                             std::vector<std::filesystem::path> files,
                                             const std::filesystem::path& directory)>;

    void set_actions(std::vector<core::Config::Action> actions, ActionHandler run) {
        actions_ = std::move(actions);
        run_action_ = std::move(run);
    }

    // The user's scripts (issue #26) in a "Scripts" submenu, on the selection and on the
    // folder's empty space (no files then); run(script, files, folder shown) starts one. Without
    // a handler, none.
    using ScriptHandler =
        std::function<void(const fs::Script& script, std::vector<std::filesystem::path> files,
                           const std::filesystem::path& directory)>;

    void set_scripts(std::vector<fs::Script> scripts, ScriptHandler run) {
        scripts_ = std::move(scripts);
        run_script_ = std::move(run);
    }

    // Lets the user choose a folder, starting in start (Nordend's own folder chooser, a process
    // of its own): chosen(folder) when one was chosen, nothing when cancelled. Without one, a
    // bookmark's "Choose Folder…" is not there.
    using FolderChooser = std::function<void(const std::filesystem::path& start,
                                             std::function<void(std::filesystem::path)> chosen)>;

    void set_folder_chooser(FolderChooser chooser) { folder_chooser_ = std::move(chooser); }

    // A program the user opened may not run yet (no execute bit): the card asks, and
    // allow_and_run() is called on "Allow and Run" (issue #17).
    void ask_to_run(const std::filesystem::path& program, std::function<void()> allow_and_run);

    // Where "New File" takes its templates from: fs::templates_dir() unless set (tests).
    void set_templates_dir(std::filesystem::path directory) {
        templates_dir_ = std::move(directory);
    }

    // A line in the status bar for a few seconds (what opening a file did).
    void show_message(std::string text, bool error) {
        if (quick_look_.is_open()) {
            quick_look_.show_notice(text, error);
        }
        status_bar_.show_message(std::move(text), error);
    }

    void draw(ui::Renderer& renderer, const ui::Rect& bounds, const theme::Palette& palette,
              ui::IconSet& icons, Clock::time_point now);

    [[nodiscard]] bool animating() const;

    void pointer(const ui::PointerEvent& event, Clock::time_point now);
    // false when event did nothing: no shortcut (shortcuts()) where the keyboard is.
    bool key(const ui::KeyEvent& event, Clock::time_point now);

    // The view shown is still loading, its thumbnails are being made, or a new folder or a rename
    // is on its way (snapshots, tests).
    [[nodiscard]] bool loading() const;

    // Thumbnails of moved or deleted items are still being taken out of the cache.
    [[nodiscard]] bool forgetting_thumbnails() const noexcept { return forgetting_; }

    // The most tabs a window opens. A saved session with more (State::kMaxTabs) comes back whole.
    static constexpr std::size_t kMaxTabs = 32;

    // Tabs (ROADMAP 9.1), a pane each; the bar above the path shows them while there are two or
    // more. Ctrl+T: a new tab on the folder shown, in the same view, shown at once.
    void new_tab();
    // A new tab on directory, right after the one shown; shown, or left behind it (a middle
    // click on a folder).
    void open_tab(const std::filesystem::path& directory, bool show);
    // "Open in New Tab(s)": folders behind the tab shown, in their order.
    void open_tabs(const std::vector<std::filesystem::path>& folders);
    // Switches to a tab already showing directory (or alias, e.g. its non-canonical symlink form,
    // without touching the filesystem), or opens a new tab on directory and shows it; with no room
    // for one, the tab shown goes there.
    void open_or_select_tab(const std::filesystem::path& directory,
                            const std::filesystem::path& alias = {});
    // Probes each folder off the window's thread, logs and skips any that is not a directory, and
    // switches to an existing tab or opens a new tab for each remaining one (for
    // org.freedesktop.Application.Open).
    void open_or_select_tabs(const std::vector<std::filesystem::path>& folders);
    // Ctrl+W, a tab's ×, a middle click on it: the tab closes; the last one stays. The tab closed
    // is kept for reopen_tab(), the last kMaxClosedTabs of them, while the window is open.
    void close_tab(std::size_t index);
    // Ctrl+Shift+T: the tab closed last comes back where it was, shown, with its view, zoom and
    // history. If its folder is gone by then, the status bar says so and the tab is dropped.
    // The folder is looked at off the window's thread first.
    void reopen_tab();

    static constexpr std::size_t kMaxClosedTabs = 10;

    // Tabs reopen_tab() can bring back (tests).
    [[nodiscard]] std::size_t closed_tab_count() const noexcept { return closed_tabs_.size(); }

    // A click on a tab, Ctrl+Tab, Ctrl+Shift+Tab, Alt+1…9.
    void select_tab(std::size_t index);

    [[nodiscard]] std::size_t tab_count() const noexcept;

    [[nodiscard]] std::size_t active_tab() const noexcept { return active_; }

    // Each tab's name: its folder's (Home, Trash, / for the root), or "A | B" when split.
    [[nodiscard]] std::vector<std::string> tab_titles() const;

    [[nodiscard]] TabBar& tab_bar() noexcept { return tab_bar_; }

    static constexpr float kMinSplitFraction = 0.2F;
    static constexpr float kMaxSplitFraction = 0.8F;
    static constexpr float kDefaultSplitFraction = 0.5F;

    // F3: opens a second pane on the current folder, or closes the inactive pane (disabled in
    // --pick).
    void toggle_split();
    void close_split();
    // Tab: moves focus between the primary and secondary panes when split.
    void switch_pane();
    // Swaps the left and right panes, keeping focus on the same pane.
    void swap_panes();
    // Opens the active pane's folder in the other pane (does nothing if not split).
    void open_same_in_other_pane();
    // Opens directory in the other pane, splitting the tab first when needed (disabled in --pick).
    void open_in_other_pane(const std::filesystem::path& directory);
    void set_split_fraction(float fraction);

    [[nodiscard]] bool is_split() const noexcept;
    [[nodiscard]] bool secondary_active() const noexcept;
    [[nodiscard]] float split_fraction() const noexcept;
    [[nodiscard]] Pane* inactive_pane() noexcept;
    [[nodiscard]] const Pane* inactive_pane() const noexcept;

    // The active pane of the active tab: its views, mode and history.
    [[nodiscard]] Pane& pane() noexcept;

    [[nodiscard]] const Pane& pane() const noexcept;

    [[nodiscard]] ColumnView& columns() noexcept { return pane().columns; }

    [[nodiscard]] GridView& grid() noexcept { return pane().grid; }

    [[nodiscard]] DetailsView& details() noexcept { return pane().details; }

    [[nodiscard]] QuickLook& quick_look() noexcept { return quick_look_; }

    [[nodiscard]] InfoPane& info_pane() noexcept { return info_pane_; }

    [[nodiscard]] Sidebar& sidebar() noexcept { return sidebar_; }

    [[nodiscard]] Breadcrumb& breadcrumb() noexcept { return breadcrumb_; }

    [[nodiscard]] PathEntry& path_entry() noexcept { return path_entry_; }

    [[nodiscard]] StatusBar& status_bar() noexcept { return status_bar_; }

    [[nodiscard]] ShortcutsOverlay& shortcuts_overlay() noexcept { return shortcuts_; }

    [[nodiscard]] SettingsPanel& settings_panel() noexcept { return settings_; }

    [[nodiscard]] NameEditor& name_editor() noexcept { return editor_; }

    // Ctrl+L: the breadcrumb becomes a field with the folder's path in it, ready to be typed
    // over (Enter goes to the path typed, Escape gives the breadcrumb back). A click on the
    // folder shown opens it with the caret at the end instead.
    void open_path_entry(PathEntry::Opening opening = PathEntry::Opening::selected);
    void open_connect_entry();

    // F2: edits the name of the selected entry, or the cursor's when none is. With several
    // selected, one name for all of them, each keeping its extension and those sharing one
    // numbered, the field over the topmost.
    void start_rename();

    // Shift+F2: the batch rename card (find and replace, numbering) for the selected entries, or
    // the cursor's.
    void start_batch_rename();

    // Ctrl+Shift+N: makes "New Folder" (or "New Folder 2"...) in the folder shown, puts the cursor
    // on it and edits its name.
    void new_folder();
    // Makes "New Folder" in the folder shown, moves the selection into it and edits its name.
    void new_folder_with_selection();
    // The folder shown could not be listed (gone, unreadable, or nothing mounted where fstab
    // mounts something): says why and true, so nothing is made or pasted into it.
    bool refuse_writing(const Folder& folder);
    // Search results hold files of many folders: nothing is pasted, dropped or made there. Shows a
    // message and returns true for them.
    bool refuse_results(const Folder& folder);

    // Ctrl+C, Ctrl+X: the selection (or the entry under the cursor) is what Ctrl+V will copy or
    // move.
    void take_selection(bool cut);

    // Ctrl+C on Quick Look's text page: text on the clipboard (no files any more). message:
    // what the status bar says; empty: how many characters or lines.
    void copy_text(std::string text, std::string message = {});

    // Ctrl+Shift+C: the path of the folder shown, as text on the clipboard.
    void copy_path();

    // Ctrl+V: copies or moves what was taken into the folder shown; when another program holds
    // the clipboard, the files it offers, else a picture or text saved as a file.
    void paste();

    // The system clipboard: Ctrl+C and Ctrl+X offer the files there too, Ctrl+V reads it, and
    // Ctrl+V in a name's field pastes its text.
    void set_system_clipboard(SystemClipboard clipboard) { system_ = std::move(clipboard); }

    void set_save_limits(fs::SaveLimits limits) noexcept { save_limits_ = limits; }  // tests

    // Another program took the clipboard: what Ctrl+C or Ctrl+X took is forgotten.
    void clipboard_lost();

    // Non-archive file paths currently held on Nordend's clipboard (empty if none or text-only).
    [[nodiscard]] std::vector<std::filesystem::path> clipboard_paths() const;

    // Drag and drop: a press on an entry moved this far starts a drag of it (of the selection,
    // when it is selected).
    static constexpr float kDragThreshold = 6.0F;

    // [view] open_on_drag: a folder (or a tab, a place, a step of the breadcrumb) a drag rests on
    // opens; giving the drag up goes back to what was shown.
    void set_open_on_drag(bool on) noexcept { open_on_drag_ = on; }

    // How long a drag rests before that, and how long what opened is then drawn at rest, and how
    // far the pointer moves, before a drop goes into something other than the folder opened.
    struct DragTimes {
        std::chrono::milliseconds rest{1000};
        std::chrono::milliseconds settle{400};
    };

    static constexpr float kDragSettleMove = 24.0F;

    void set_drag_times(DragTimes times) noexcept { drag_times_ = times; }  // tests

    // The image under the pointer while dragging, in logical pixels.
    static constexpr std::int32_t kDragIconWidth = 220;
    static constexpr std::int32_t kDragIconHeight = 40;
    // How close to the top or bottom of a view a drag scrolls it.
    static constexpr float kAutoScrollEdge = 40.0F;

    void set_drag_and_drop(DragAndDrop dnd) { dnd_ = std::move(dnd); }

    // A drag over the window, from Nordend or another program.
    void drop_event(const ui::DropEvent& event);

    // Nordend's drag ended (dropped somewhere or not).
    void drag_ended(bool dropped = false);

    // Nordend is dragging entries.
    [[nodiscard]] bool dragging() const noexcept { return drag_.has_value(); }

    // A press on empty space (or on an entry's row away from its icon and name) moved past
    // kDragThreshold draws a rubber band: what it touches is selected, with Ctrl added to what
    // was selected. Beyond the top or bottom of its list the list scrolls under it.
    [[nodiscard]] bool banding() const noexcept { return band_.has_value(); }

    // The image under the pointer: the first entry's icon and name, or how many there are.
    void draw_drag_icon(ui::Renderer& renderer, const ui::Rect& bounds,
                        const theme::Palette& palette, ui::IconSet& icons) const;

    // Ctrl+D, "Add to Sidebar" and folders dropped by the bookmarks: added to the GTK bookmarks
    // (the sidebar's, and other programs' file choosers), on a worker, one change at a time.
    // Folders already there and anything not a folder are left out, with a message.
    void add_to_sidebar(std::vector<std::filesystem::path> folders);
    void add_network_to_sidebar(const std::string& uri);

    // "Remove from Sidebar" on a bookmark.
    void remove_from_sidebar(const std::filesystem::path& folder);

    // A bookmark renamed (an empty label: the folder's own name), pointed to another folder
    // (keeping its label and place; refused when that folder has one already), moved among the
    // shown bookmarks (-1 up, +1 down). Through the same queue as add_to_sidebar().
    void rename_bookmark(const std::filesystem::path& folder, std::string label);
    void repoint_bookmark(const std::filesystem::path& from, std::filesystem::path to);
    void move_bookmark(const std::filesystem::path& folder, int step);

    // Network bookmark edits in the GTK bookmarks file (same worker queue).
    void remove_network_from_sidebar(const std::string& uri);
    void rename_network_bookmark(const std::string& uri, std::string label);
    void move_network_bookmark(const std::string& uri, int step);

    // Places and Drives arranged from the sidebar's menu and Alt+Up, Alt+Down (issue #54),
    // kept in state.toml. Moving one keeps the whole section's order as shown, which goes
    // before [sidebar] places_order or drives_order; hiding one adds to places_hidden or
    // drives_hidden, even over a name config.toml's order keeps. A bookmark moves as
    // move_bookmark(); an entry with no name (sidebar_name()) stays where it is.
    void move_place(const fs::Place& place, int step);
    void hide_place(const fs::Place& place);
    // What the menu arranged, from elsewhere: the file chooser shows Nordend's (state.toml).
    void set_sidebar_menu(fs::SidebarRules menu);
    // A place hidden from the menu shown again (Ctrl+K, "Show in Sidebar").
    void show_in_sidebar(const std::string& name);
    // The menu's orders forgotten: config.toml's again (Ctrl+K, "Reset Sidebar Order").
    void reset_sidebar_order();

    // The sidebar's menu on an entry (a right click): a disk's mount and eject, a bookmark's
    // edits, the trash's "Empty Trash…", and Move Up, Move Down, Hide from Sidebar.
    void place_menu(const fs::Place& place, float x, float y);

    // A place's name in [sidebar]'s keys: its key ("filesystem" for the file system in Drives),
    // else a disk's file system UUID or its mount point; empty for a bookmark, a disk with neither,
    // or a name state.toml could not keep (not UTF-8).
    [[nodiscard]] static std::string sidebar_name(const fs::Place& place);

    // The bookmarks file: fs::bookmarks_file() unless set (tests).
    void set_bookmarks_file(std::filesystem::path file) { bookmarks_file_ = std::move(file); }

    // The mount table read for sidebar disk usage, read-only phones and thumbnails (tests).
    void set_mountinfo(std::filesystem::path path);

    // Runs once the bookmarks file was written: the app reads the places again.
    void set_places_reload(std::function<void()> reload) { places_reload_ = std::move(reload); }

    void set_devices(Devices devices) { devices_ = std::move(devices); }

    void set_network_shares(NetworkShares shares);

    // A place chosen in the sidebar: opened, after mounting a disk or connecting a network share.
    void open_place(const fs::Place& place);

    // An address typed in the header: its share is connected and opened. False, with a message,
    // when it is malformed.
    bool open_address(std::string_view address);

    // The places with the shares opened from an address, which are not in the bookmarks file.
    [[nodiscard]] std::vector<fs::Place> with_typed_shares(std::vector<fs::Place> places) const;

    // A network share place: connect (optionally opening in current or new tab), cancel an
    // in-flight connect, or disconnect (checking disk_busy() and leaving open tabs first).
    void connect_network_place(const fs::Place& place, bool open_after, bool new_tab);
    void cancel_network_connect(const std::string& uri);
    void cancel_all_network_connects();
    void unmount_network_place(const fs::Place& place);
    void ask_network_unmount(const fs::Place& place, const std::string& mp_key, bool retry);

    // A disk's place: mounted (then opened, when open), unmounted, or ejected (unmounted and
    // powered off, the view going home first when it shows that disk), with a message.
    // A locked disk asks for its passphrase first.
    void mount_place(const fs::Place& place, bool open);
    void unmount_place(const fs::Place& place);
    void lock_place(const fs::Place& place);
    void eject_place(const fs::Place& place);

    // A disc image (.iso): mounted read-only, then opened, with a message.
    void mount_image(const std::filesystem::path& image);

    // An archive the base engine reads (zip, tar, tar.gz, .gz): Enter opens it as a folder.
    [[nodiscard]] bool opens_as_folder(const fs::Entry& file) const;

    // Said when something would change an archive's insides.
    static constexpr const char* kArchiveReadOnly =
        core::translatable("Nothing inside an archive can be changed");

    // "Extract Here" on one or more archives: each archive's entries into its folder, inside a new
    // folder named after it unless it holds one item only.
    void extract_here(const std::filesystem::path& archive);
    void extract_here(std::vector<std::filesystem::path> archives);

    // "Compress to .zip" / ".tar.gz": the selection (or the cursor's entry) into one archive next
    // to it, renamed at once when it arrives.
    void compress(bool tar_gz);

    // "Create Link": a symbolic link to each of the selection (or the cursor's entry) next to it,
    // "Link to P1.ORF", selected when it arrives. Ctrl+Z moves the links to the trash, as it does
    // copies.
    void create_links();
    // "Go to Link Target" (issue #61): the cursor's symbolic link followed one step, read on a
    // worker; the folder that holds its target opened with the cursor on it, or a message when it
    // leads nowhere. Not in the trash or an archive.
    void go_to_link_target();
    // The cursor's entry is one symbolic link, which go_to_link_target() can follow.
    [[nodiscard]] bool can_go_to_link_target() const;

    // Where a drop would go now, as the views mark it.
    [[nodiscard]] const DropMark& drop_mark() const noexcept { return drop_mark_; }

    // Delete: moves the selection (or the entry under the cursor) to the trash, and the cursor to
    // the entry after it.
    void trash();

    // Where Delete puts what is on the home trash's disk: fs::home_trash() unless set (tests).
    void set_home_trash(std::filesystem::path trash) { home_trash_ = std::move(trash); }

    // Extra non-mount-point trash top directories (e.g. nested btrfs subvolumes) from state.toml.
    void set_extra_trashes(std::vector<std::filesystem::path> tops);

    // The context menu at (x, y): the selection's when there is one, else the folder's. From the
    // keyboard (Menu, Shift+F10), by the cursor's entry.
    void open_menu(float x, float y, bool keyboard);
    void open_menu_from_keyboard();

    [[nodiscard]] ContextMenu& context_menu() noexcept { return menu_; }

    // Ctrl+K (ROADMAP 8a): the command palette with palette_items(), the recently used first.
    void open_palette();

    // What the palette offers now: every command that can be used here (the shortcuts' and the
    // menus'), each going the way its key or menu item goes; the sidebar's places ("Go to …");
    // the other tabs ("Tab 2: …").
    [[nodiscard]] std::vector<PaletteItem> palette_items();

    [[nodiscard]] CommandPalette& command_palette() noexcept { return palette_; }

    // The palette's recently used items, most recent first (state.toml).
    [[nodiscard]] const std::vector<std::string>& palette_recent() const noexcept {
        return palette_recent_;
    }

    // Ctrl+F (ROADMAP 8b): the palette finds files under the folder shown, matched by their paths.
    void open_finder();

    // Ctrl+S: the palette's card takes a name pattern ("*.ORF", "IMG_00??.*", or text found
    // anywhere in a name) and counts the entries shown that match as it is typed; Enter selects
    // them, "Add … to the Selection" keeps what was selected too. Not while saving in the file
    // chooser, where the cursor's file gives the name.
    void open_pattern();

    // While finding files: the finder (tests); nullptr otherwise.
    [[nodiscard]] FileFinder* file_finder() noexcept { return finder_.get(); }

    // What happens once a file found is shown: nothing more, Quick Look, or its application.
    enum class FoundAction : std::uint8_t { show, quick_look, open };

    // Shows root/relative in the view: the columns unfold down to it (from their first folder
    // when it is inside it), the grid and the details open its folder; the cursor on it. Then
    // after, once it is there (settle_found()).
    void show_found(const std::filesystem::path& root, const std::string& relative,
                    FoundAction after);

    // Runs show_found()'s action once its folder is shown with the cursor on the file; draw()
    // calls it, tests too. A key or a click meanwhile forgets it.
    void settle_found(Clock::time_point now);

    // Quits Nordend (Ctrl+Q, the palette's "Quit", the window's × and compositor close).
    // Without one, no "Quit" in the palette.
    void set_quit_handler(std::function<void()> quit) { quit_ = std::move(quit); }

    // Quits right away when idle; while transfers are running or queued (including paused),
    // opens quit_dialog() so only an explicit click on "Stop and Quit" cancels them and quits.
    void request_quit();

    // Choosing files for an application (nordend --pick, the desktop's file chooser).
    // An application's own choice in the chooser: a list ("Encoding": UTF-8, Latin-1) or, without
    // options, a checkbox ("Open read-only": "true" or "false").
    struct Choice {
        std::string id;
        std::string label;
        std::vector<std::pair<std::string, std::string>> options;  // id, label
        std::string selected;  // an option's id, or "true"/"false"

        [[nodiscard]] bool operator==(const Choice&) const = default;
    };

    struct Pick {
        bool multiple{false};
        bool folders{false};                  // folders are chosen; files are not listed
        std::string accept_label;             // the application's word ("_Open"); empty: ours
        std::vector<fs::FileFilter> filters;  // empty: every file
        std::size_t filter{0};                // the one in use at first
        std::vector<Choice> choices;
        // Saving: the name field shows name. With files (several saved at once), a folder is
        // chosen and each of them goes into it.
        bool save{false};
        std::string name;
        std::vector<std::string> files;
    };

    // What was chosen: the paths, the filter in use (nullopt without filters), and each choice's
    // id with what is selected in it.
    struct Picked {
        std::vector<std::filesystem::path> paths;
        std::optional<std::size_t> filter;
        std::vector<std::pair<std::string, std::string>> choices;
    };

    using Chosen = std::function<void(Picked picked)>;

    // From now on Enter or a double click on a file (with Pick::multiple, the selected files),
    // Ctrl+Enter and the bar's button choose; Escape (once nothing on screen takes it: a menu, a
    // dialog, Quick Look) and Cancel cancel. A bar over the status bar shows the filter, the
    // choices and the buttons. Folders open as always; with Pick::folders, Ctrl+Enter and the
    // button choose the folder under the cursor, else the one shown.
    //
    // Saving (Pick::save): the name field has the keyboard (Tab: the view, and back); Enter
    // saves into the folder shown, a name that is a folder opens it, one that exists asks
    // before replacing it; a file the cursor goes to lends its name. Pick::files: the folder is
    // chosen as with Pick::folders, and the names already there are asked about at once.
    void set_pick(Pick pick, Chosen chosen, std::function<void()> cancel);

    [[nodiscard]] bool picking() const noexcept { return pick_.has_value(); }

    // The filter in use (nullopt without filters); another one, as the bar's list does.
    [[nodiscard]] std::optional<std::size_t> pick_filter() const;
    void set_pick_filter(std::size_t index);

    // A choice set to option (an option's id, or "true"/"false"), as the bar does.
    void set_pick_choice(std::size_t choice, std::string option);

    // The bar's button: what Ctrl+Enter does.
    void accept_pick();

    // Saving: a file the cursor moved to (in the same folder) lends its name to the field.
    // draw() calls it; tests too.
    void follow_pick_cursor();

    [[nodiscard]] const ConfirmDialog& confirm_dialog() const noexcept { return confirm_; }

    [[nodiscard]] const PassphraseCard& passphrase_card() const noexcept { return passphrase_; }

    [[nodiscard]] const NetworkAuthCard& network_auth_card() const noexcept {
        return network_auth_;
    }

    [[nodiscard]] const ConfirmDialog& quit_dialog() const noexcept { return quit_confirm_; }

    [[nodiscard]] ConfirmDialog& quit_dialog() noexcept { return quit_confirm_; }

    [[nodiscard]] const RenamePanel& rename_panel() const noexcept { return rename_panel_; }

    [[nodiscard]] const DiskUsagePanel& disk_usage_panel() const noexcept {
        return disk_usage_panel_;
    }

    [[nodiscard]] DiskUsagePanel& disk_usage_panel() noexcept { return disk_usage_panel_; }

    [[nodiscard]] const OperationsPanel& operations_panel() const noexcept {
        return operations_panel_;
    }

    [[nodiscard]] OperationsPanel& operations_panel() noexcept { return operations_panel_; }

    // Opens the operations queue card.
    void open_operations();
    void open_settings();

    // Reloads the folder shown in the active pane (F5).
    void refresh_current_folder();

    // Pauses or resumes the transfer queue.
    void toggle_pause_transfer();

    // Cancels one running or queued transfer by its id.
    void cancel_transfer(fs::TransferId id);

    // Retries the failed items of a recent copy or move operation by its retry id.
    void retry_operation(std::uint64_t id);

    // Opens the Disk Usage overlay (Treemap + Sunburst) for a local folder.
    void open_disk_usage(const std::filesystem::path& folder);

    [[nodiscard]] const PickBar& pick_bar() const noexcept { return pick_bar_; }

    // "New File": makes name (from a template when from is set) in the folder shown, puts the
    // cursor on it and edits its name.
    void new_file(const std::string& name, const std::filesystem::path& from);
    void new_empty_file();

    // Shift+Delete, and Delete in the trash folder: asks on a card (how many items, how many MB),
    // then deletes the selection (or the entry under the cursor) for good with its darktable
    // sidecars, on the transfer thread; the cursor goes on to the entry after it.
    void erase();

    // "Empty Trash": asks on a card, then deletes everything in every trash for good.
    void empty_trash();

    [[nodiscard]] ConfirmDialog& confirm_dialog() noexcept { return confirm_; }

    // In the trash folder: puts the selection (or the entry under the cursor) back where it was,
    // with its darktable sidecars, and the cursor on the entry after it.
    void restore();

    // Renames entries of the folder shown all at once (batch renaming), sidecars along, as one
    // operation for Ctrl+Z: all of them, or none. The new names are selected.
    void rename_entries(std::vector<fs::NameChange> changes);

    // Ctrl+Z: undoes the last operation on files (a rename, a new folder or file, a copy, a move,
    // a trashing, a restore) by doing its inverse: copies and new entries go to the trash, never
    // deleted. Ctrl+Shift+Z: undoes the undo. Only the last one, while Nordend runs.
    void undo();
    void redo();

    // What Ctrl+Z would undo, and Ctrl+Shift+Z redo.
    [[nodiscard]] const std::optional<FileOperation>& last_operation() const noexcept {
        return undo_;
    }

    [[nodiscard]] const std::optional<FileOperation>& undone_operation() const noexcept {
        return redo_;
    }

    // Stops the transfer running (the status bar's ×).
    void cancel_transfer();

    [[nodiscard]] ConflictDialog& conflict_dialog() noexcept { return conflict_; }

    [[nodiscard]] const CutMarks& cut_marks() const noexcept { return cut_marks_; }

    [[nodiscard]] std::size_t transfers_pending() const noexcept;

    // See fs::TransferQueue::set_working_handler().
    void set_working_handler(std::function<void(bool working)> working) {
        transfers_.set_working_handler(std::move(working));
    }

    // The operations done until none was left, without those cancelled.
    struct OperationsDone {
        struct Result {
            std::filesystem::path folder;
            std::vector<std::string> names;
            Folder::PickClock::time_point started{};
        };

        std::size_t count{0};
        bool problems{false};  // something could not be done, or came with a warning
        bool quitting{false};  // the window closes once this operation finishes
        std::chrono::steady_clock::duration time{};
        std::optional<Result> result;
    };

    // Called when the last operation is done, unless all of them were cancelled.
    void set_operations_done_handler(std::function<void(const OperationsDone&)> done) {
        operations_done_handler_ = std::move(done);
    }

    // Opens or switches to the operation's destination and selects what arrived unless the user
    // changed the selection meanwhile.
    void show_operation_result(const OperationsDone::Result& result);

    // Leaving a folder with at least this many entries (shown + hidden) schedules an idle heap
    // trim so freed listing and sort-key blocks return to the system.
    static constexpr std::size_t kLargeFolderTrimThreshold = 10000;

    // What the views hold, as lines for the memory report (ROADMAP 6.3b).
    [[nodiscard]] std::vector<std::string> memory_lines() const;

    // True when an idle malloc_trim(0) timer is scheduled (tests; always false without glibc).
    [[nodiscard]] bool idle_trim_pending() const noexcept { return idle_trim_.pending(); }

    // After a GL context reset: drops cached GPU textures in Thumbnails and Quick Look so they
    // are recreated on the replacement context.
    void on_context_lost();

private:
    // Where a drop at (x, y) goes: a folder, and how it is marked.
    struct DropTarget {
        std::filesystem::path folder;
        DropMark mark;                               // in a view
        std::optional<std::filesystem::path> place;  // in the sidebar
        std::optional<std::filesystem::path> crumb;  // in the breadcrumb
        bool bookmark{false};  // the sidebar's bookmarks: added there, nothing moves
    };

    // A change to the bookmarks file, waiting its turn.
    struct BookmarkChange {
        std::vector<std::filesystem::path> add;
        std::optional<std::filesystem::path> remove;
        std::optional<std::pair<std::filesystem::path, std::string>> rename;  // folder, label
        std::optional<std::pair<std::filesystem::path, std::filesystem::path>> repoint;  // from, to
        std::optional<std::pair<std::filesystem::path, int>> move;  // folder, step
        std::optional<std::string> add_network;
        std::optional<std::string> remove_network;
        std::optional<std::pair<std::string, std::string>> rename_network;  // uri, label
        std::optional<std::pair<std::string, int>> move_network;            // uri, step
    };

    void next_bookmark_change();

    [[nodiscard]] std::optional<DropTarget> drop_target_at(float x, float y) const;
    // What the view shown has at (x, y).
    [[nodiscard]] std::optional<ViewHit> view_hit(float x, float y) const;
    // Why paths cannot go into folder; empty when they can (into the trash, always).
    [[nodiscard]] static std::string refusal(const std::filesystem::path& folder,
                                             const std::vector<std::filesystem::path>& paths);
    void show_drop_target(const std::optional<DropTarget>& target);

    // What the drag over the window carries.
    struct DropContent;
    struct Carried;
    [[nodiscard]] Carried carried() const;
    // Where a drop at the pointer goes now; nullopt where carried cannot go.
    [[nodiscard]] std::optional<DropTarget> allowed_target(const Carried& carried);
    // The drag is at (drop_x_, drop_y_), or what is there changed.
    void move_drag();

    // What a drag rests on that would open: folder, by its entry's name in a view, or the tab
    // whose first pane has the number tab.
    struct HoverSpot {
        std::filesystem::path folder;
        std::string entry;
        std::optional<std::uint64_t> tab;

        bool operator==(const HoverSpot&) const = default;
    };

    // Just opened: until it is loaded, drawn at rest for a while and the pointer has moved, a drop
    // goes into opened as a whole (the pointer never chose what appeared under it) or, after a
    // tab (opened empty), nowhere.
    struct Landing {
        std::filesystem::path opened;
        float opened_x{0.0F};
        float opened_y{0.0F};
        std::optional<Clock::time_point> still{};  // NOLINT(readability-redundant-member-init)
        float still_x{0.0F};                       // the pointer then
        float still_y{0.0F};
    };

    // A pane as it was before a drag opened something in it. pane is null for the columns, which
    // put away what they close themselves (ColumnView::open_beside).
    struct LeftPane {
        std::uint64_t serial{0};
        std::unique_ptr<Pane> pane;
        std::vector<HistoryStep> history;
        std::size_t here{0};
    };

    struct Hover {
        std::optional<HoverSpot> over;
        core::EventLoop::SourceId timer{0};  // over's rest, or the landing's
        std::optional<core::CancelToken> look;
        std::optional<Landing> landing;
        std::optional<std::uint64_t> from;  // the pane active before the first opening
        std::vector<LeftPane> left;
    };

    [[nodiscard]] std::optional<HoverSpot> hover_spot() const;
    [[nodiscard]] const Pane& pane_at(float x, float y) const;

    // The list under the drag and how far it is scrolled.
    struct ListOffset {
        std::shared_ptr<Folder> folder;
        float offset{0.0F};
    };

    [[nodiscard]] std::optional<ListOffset> list_offset();
    void follow_hover();
    void stop_hover();
    void look_at_hovered();
    void open_hovered(const HoverSpot& spot);
    void settle_landing();  // after a frame
    [[nodiscard]] std::optional<DropTarget> landing_target();
    // The drag is over: back to what was shown, but for the pane whose view took the drop.
    void end_hover(const std::optional<DropTarget>& taken);
    // The view changes by itself in the middle of a drag (a disk goes): back to what was shown, and
    // nothing takes a drop until that has settled as well.
    void pull_drag_back();
    struct Press;
    // Starts Nordend's drag from press.
    void start_drag(Press press);
    // Drops paths into folder: below base in Nordend's drag (Ctrl copies, Shift moves, else the
    // same disk moves), or another program's (base empty) with the action agreed.
    void drop_paths(const std::filesystem::path& folder, std::vector<std::filesystem::path> paths,
                    const std::filesystem::path& base, bool move);

    // What another program's drop carries besides files, as a type it offers.
    struct DropContent {
        std::string type;
        fs::Saving kind{fs::Saving::text};
    };

    // Another program's drop into folder; move: the action agreed was a move.
    struct ForeignDrop {
        std::uint64_t number{0};
        std::filesystem::path folder;
        bool move{false};
    };

    // A picture first, else text; nullopt for neither, for a password manager's secret, or for
    // Nordend's own drag or copy out of an archive (its paths as text) seen by another window.
    [[nodiscard]] static std::optional<DropContent> drop_content(
        const std::vector<std::string>& types);

    enum class ContentSource : std::uint8_t { drop, clipboard };

    struct Carried {
        bool files{false};
        std::optional<DropContent> content;      // another program's, besides files
        std::vector<std::filesystem::path> own;  // Nordend's drag
    };

    // A drop of no files read on: a picture or text saved, else the web addresses among its URIs
    // as text, else why nothing happens.
    void drop_without_files(const ForeignDrop& drop, const std::optional<DropContent>& content,
                            const std::vector<std::string>& web, std::size_t refused);
    // Saves the drop's content as a new file, on a worker; then the drop is done.
    void save_drop(const ForeignDrop& drop, const DropContent& content);
    // Saves a picture or text from a drop or the clipboard on a worker; closes fd.
    void save_content(const std::filesystem::path& folder, int fd, fs::Saving kind,
                      ContentSource from, std::function<void(bool saved)> finish = {});
    // Done with a drop: a move is never finished as taken, so the source keeps its files until
    // Nordend moves them itself.
    void end_drop(const ForeignDrop& drop, bool saved) const;
    // A file saved from a drop or the clipboard: selected when its folder is shown, trashed by
    // Ctrl+Z; or why not.
    void content_saved(const std::filesystem::path& folder, const fs::Saved& saved,
                       Folder::PickClock::time_point started, ContentSource from);
    // Alt held at a drop of Nordend's own drag: a menu at the drop point asks whether to move,
    // copy or link paths into folder.
    void drop_menu(const std::filesystem::path& folder, std::vector<std::filesystem::path> paths,
                   const std::filesystem::path& base);
    // A link in destination to each of paths, as one operation for Ctrl+Z.
    void link_paths(const std::filesystem::path& destination,
                    const std::vector<std::filesystem::path>& paths);
    // Copies or moves paths into destination as one operation.
    void transfer_paths(const std::filesystem::path& destination,
                        const std::vector<std::filesystem::path>& paths, bool move,
                        std::optional<std::uint64_t> empty_clipboard, bool from_archive = false,
                        const std::filesystem::path& base = {});

    struct OtherPaneTransfer {
        std::filesystem::path destination;
        std::filesystem::path base;
        std::vector<std::filesystem::path> paths;
        bool from_archive{false};
        bool can_move{false};
    };

    // Snapshot of the selection and the other pane's folder when a menu or palette opens.
    [[nodiscard]] std::shared_ptr<const OtherPaneTransfer> other_pane_transfer(
        const Folder& source) const;
    void transfer_to_other_pane(const OtherPaneTransfer& transfer, bool move);
    // Enter on files inside an archive: extracted into a private folder, then opened.
    void open_from_archive(const Folder& folder, std::vector<fs::Entry> files);
    void scroll_near_edge();
    // The rubber band: where it runs in the view shown, the selection it makes, the list
    // scrolled under it (on a timer, while the pointer is beyond an edge), the band drawn.
    [[nodiscard]] std::optional<BandLane> band_lane(const Folder& folder) const;
    void start_band(float x, float y);
    void update_band();
    // let_go: the button came up, and the cursor goes where the band ended.
    void end_band(bool let_go = false);
    void scroll_band();
    void draw_band(ui::Renderer& renderer, const theme::Palette& palette) const;
    void stop_auto_scroll();
    // The folder shown into the history: a new step when it changed, else its cursor.
    void note_location();

    // A tab closed, as reopen_tab() brings it back: what state.toml keeps of a tab, its history
    // and where it was in the bar.
    struct ClosedTab {
        State::Tab tab;
        std::vector<HistoryStep> history;
        std::size_t here{0};
        std::vector<HistoryStep> split_history;
        std::size_t split_here{0};
        std::size_t index{0};
        bool off_disk{false};  // the trash, or inside an archive: no folder on disk to look for
        bool split_off_disk{false};  // the same for the secondary pane
    };

    // One tab in the window: a primary pane and an optional secondary pane for split view.
    struct Tab {
        std::unique_ptr<Pane> primary{nullptr};
        std::unique_ptr<Pane> secondary{nullptr};
        bool secondary_active{false};
        bool split_by_option{false};  // [view] split_view: alone, it is no session to save
        float split_fraction{kDefaultSplitFraction};
    };

    // reopen_tab() once the tab's folder is known to be there.
    void bring_back(ClosedTab closed);
    // close_tab() without the last-tab rule; remember: kept for reopen_tab().
    void remove_tab(std::size_t index, bool remember);
    // restore_tabs(): the pane numbered serial closes if folder turns out gone (the last one
    // opens start).
    void drop_if_gone(std::uint64_t serial, const std::filesystem::path& folder,
                      const StartFolder& start);
    [[nodiscard]] Pane* pane_numbered(std::uint64_t serial) const;
    [[nodiscard]] std::optional<std::pair<std::size_t, bool>> find_pane(std::uint64_t serial) const;
    void show_groups(
        const std::vector<std::pair<std::filesystem::path, std::vector<std::string>>>& groups,
        bool details);

    // What state.toml keeps of a tab or a single pane (state(), close_tab()).
    [[nodiscard]] State::Tab::Split split_of(const Pane& pane) const;
    [[nodiscard]] State::Tab tab_of(const Tab& tab) const;
    // The pane shown takes folder, view, cursor and zoom (restore_tabs(), reopen_tab()).
    void restore_pane(const std::filesystem::path& folder, Mode mode,
                      const std::filesystem::path& root, const std::string& cursor,
                      std::optional<std::size_t> list_size, std::optional<std::int32_t> grid_icon,
                      std::size_t window_list, std::size_t window_grid);
    void restore_tab(const State::Tab& tab, std::size_t window_list, std::size_t window_grid);
    // The folder pane shows into its history: a new step when it changed (true), else its
    // cursor.
    static bool note_location(Pane& pane);
    // The view folder takes with per_folder: its own, else the one chosen last in pane.
    [[nodiscard]] Mode mode_for(const Pane& pane, const std::filesystem::path& folder) const;
    // The pane shown takes folder's view and order (per_folder); before it shows folder, only
    // the order.
    void take_folder_view(const std::filesystem::path& folder, bool shown);
    // The pane shown in mode, its folder handed over; the pointer is the caller's.
    void show_mode(Mode mode);
    // The view and order of pane() become the folder shown's own (per_folder).
    void remember_folder_view();
    static void order_pane(Pane& pane, fs::SortKey key, bool descending);
    // Before the pane at index goes: a ClosedTab for reopen_tab(), the oldest dropped past
    // kMaxClosedTabs.
    void remember_closed(std::size_t index);

    // Goes through the history by direction (-1 back, 1 forward), each step looked at off the
    // window's thread first (on its own mount's): those gone leave the history.
    void travel(int direction);
    // travel() from the step shown: the next one that way looked at, gone ones noted in gone.
    void look_ahead(int direction, std::vector<std::string> gone);
    void arrive(std::size_t step_index);  // the history step shown, its cursor where it was
    void report_gone(const std::vector<std::string>& names);
    void trash_done(const fs::TransferResult& result);
    void remember_extra_trash(const std::filesystem::path& top);
    void reload_trash_views();
    void compress_done(const fs::TransferRequest& request, const fs::TransferResult& result,
                       Folder::PickClock::time_point submitted);
    void links_done(const fs::TransferRequest& request, const fs::TransferResult& result,
                    Folder::PickClock::time_point submitted);
    void restore_done(const fs::TransferResult& result);
    void swap_done(const fs::TransferResult& result);
    // Ctrl+V has something to paste: what was taken here, or another program's files, picture
    // or text.
    [[nodiscard]] bool can_paste() const;
    // Pastes files read from the system clipboard (at generation) into destination.
    void paste_files(const std::filesystem::path& destination, const ClipboardFiles& files,
                     std::uint64_t generation);
    // Why an operation runs: the user's, or an undo or redo of one.
    enum class Purpose : std::uint8_t { user, undo, redo };

    // A new batch: the transfers of one operation, recorded as one when the last is done.
    std::uint64_t open_batch(Purpose purpose, FileOperation::Kind kind);
    // Every transfer goes through here; batch 0: not recorded (a permanent delete).
    // empty_clipboard: another program's cut, read from the clipboard at that generation:
    // emptied once something arrived, unless it changed meanwhile.
    fs::TransferId submit(fs::TransferRequest request, std::uint64_t batch,
                          std::optional<std::uint64_t> empty_clipboard = std::nullopt);
    // An operation done: what Ctrl+Z undoes now (or, for an undo, what Ctrl+Shift+Z redoes).
    void record(FileOperation operation, Purpose purpose, bool failed, std::uint64_t batch = 0,
                std::uint64_t retry_of = 0);
    // Remembers an operation of the user's for Ctrl+Z, also while an undo is on its way.
    void remember(FileOperation operation);
    // Starts the inverse of operation, for an undo or a redo.
    void start_inverse(const FileOperation& operation, Purpose purpose);
    // Calls then at once for paths in one folder, or picked below base (empty: not known), else
    // after a worker looked up their disks. Those of a turn come after those before it
    // (in_turns()).
    void with_sources(std::vector<std::vector<std::filesystem::path>> turns,
                      const std::filesystem::path& base,
                      std::function<void(std::vector<fs::SourceItems>)> then);
    // Moves paths to the trash as one operation of purpose.
    void trash_paths(std::vector<std::filesystem::path> paths, Purpose purpose,
                     const std::filesystem::path& base = {});
    // Undoes a copy or a restore: swaps what replaced a file with it, and trashes the rest.
    void trash_placed(const FileOperation& operation, Purpose purpose);
    void submit_trash(std::vector<fs::SourceItems> sources,
                      const std::vector<std::filesystem::path>& strangers, std::uint64_t batch);
    void submit_swap(const std::vector<fs::KeptFile>& kept, std::uint64_t batch);

    // The regular files among the targets (what "Allow Running as Program" changes), and
    // whether every one of them may run already. Offered (files not empty) only when it means
    // something: one of them may run already, or each is of a type that runs (a program, an
    // AppImage, a script: application/x-executable and its kin) or not known yet; never with a
    // folder among them, in the trash or in the file chooser.
    struct RunningTargets {
        std::vector<std::filesystem::path> files;
        bool all_run{false};
    };

    [[nodiscard]] RunningTargets running_targets(const Folder& folder) const;
    // Lets the targeted files run as programs (u+x), or no longer (a-x), on a worker.
    void set_running(bool allow);
    // A change of permissions done (the user's, an undo or a redo): recorded and said.
    void modes_done(const fs::ModeResult& result, Purpose purpose);
    void report_done(const fs::TransferRequest& request, const fs::TransferResult& result,
                     Folder::PickClock::time_point submitted, bool select_arrived = true);
    void select_arrived_in_active_tab(const std::filesystem::path& destination,
                                      const std::vector<std::string>& placed,
                                      Folder::PickClock::time_point since);

    // Thumbnails to drop from the cache: those of moved items' old places (and of what was in
    // them, for folders) and of what is gone. One pass at a time on a worker; the next ones wait,
    // gathered.
    struct Forgotten {
        std::vector<fs::PlacedItem> moved;  // left alone when the old place is there again
        std::vector<std::filesystem::path> files;
        std::vector<std::filesystem::path> folders;
    };

    void forget_thumbnails(Forgotten forgotten);
    void forget_thumbnails(const fs::TransferRequest& request, const fs::TransferResult& result);
    void forget_next();
    // Ctrl+C, Ctrl+X and Ctrl+V for the text field that has the keyboard, found in take_key()'s
    // order: the palette's, a name being edited, a bookmark's label, the save bar's name. With
    // nothing selected Ctrl+C and Ctrl+X do nothing but are still the field's, never the files'.
    // false for other keys.
    bool text_field_key(const ui::KeyEvent& event);

    // A text field the user opened, or a card with one, has the keyboard.
    [[nodiscard]] bool typing_in_field() const;

    // An operation's question waits, neither drawn nor answered, while the user types in a field
    // or answers another question.
    [[nodiscard]] bool conflict_asks() const;
    [[nodiscard]] bool confirm_asks() const;
    // Ctrl+V in a text field: the clipboard's text, into the field that has the keyboard.
    void paste_text();
    // Lists a folder for the path entry on a worker (read_directory, or an archive's tree when
    // the path goes through one), and hands it to done on the loop thread.
    [[nodiscard]] core::CancelToken list_for_entry(const std::filesystem::path& folder,
                                                   std::function<void(PathEntry::Listing)> done);
    // "Open With…" in the palette: the palette again, with the applications for the cursor's entry.
    void open_with_palette();
    // Whether "Set Default Application…" is offered for folder's current cursor and selection.
    [[nodiscard]] bool can_set_default_app(const std::shared_ptr<Folder>& folder) const;
    // "Set Default Application…" in the palette: loads choices, then opens the default-app picker.
    void set_default_palette();
    void open_set_default_palette(const std::string& mime, const std::vector<AppChoice>& apps);
    // The palette's list from the finder's results.
    void refresh_found();
    // "Show All Results" for what is typed, when anything is.
    void offer_results(const std::string& query);
    // The search results in every tab; recheck_results() has them look at what an operation
    // changed.
    std::vector<std::shared_ptr<Folder>> shown_results();
    void recheck_results(const std::vector<std::filesystem::path>& changed,
                         const std::vector<fs::PlacedItem>& renamed = {});
    void recheck_results(const fs::TransferRequest& request, const fs::TransferResult& result);
    std::vector<MenuItem> results_menu();
    void refresh_pattern(const std::string& typed);
    void select_pattern(const std::string& glob, bool add);
    void erase_done(const fs::TransferRequest& request, const fs::TransferResult& result);
    // Opens the card for request (erase or empty_trash), adds up what it removes on a worker and
    // submits it once confirmed and added up; after runs when it is confirmed.
    void ask_erase(fs::TransferRequest request, std::string title, std::function<void()> after,
                   std::string note = {}, bool require_gvfs_share = false);
    // Delete asks and removes for good there: the share has no trash.
    [[nodiscard]] bool deletes_from_server(const Folder& folder) const;
    // The delete confirmed and added up goes to the transfer thread.
    void submit_erase();
    // The sidebar's places, the trash's icon full or empty.
    void show_places();
    // Reads used-space fractions for mounted devices on a worker (sidebar bars).
    void refresh_disk_usage();
    // place is hidden from the sidebar's menu.
    [[nodiscard]] bool hidden_by_menu(const fs::Place& place) const;
    // Move Up, Move Down and Hide from Sidebar for a place or a disk; none without a name.
    [[nodiscard]] std::vector<MenuItem> arrange_items(const fs::Place& place);
    // Puts the cursor on the entry after the last one of going that stays (else the one before).
    static void cursor_after(Folder& folder, const std::unordered_set<std::string>& going);
    // The folder the keyboard is in: the focused column's, or the grid's.
    [[nodiscard]] std::shared_ptr<Folder> current_folder() const;
    void run(Command command, Clock::time_point now);
    // Opens the selected files when the cursor is on a file (only the cursor's when it is not
    // selected); false when the cursor is on a folder or nowhere.
    bool open_selection();
    void take_entries(const Folder& folder, std::vector<std::string> names, bool cut);
    void copy_shown();
    void open_shown(Clock::time_point now);
    // Hands paths to chosen_ (one only without Pick::multiple).
    void choose(std::vector<std::filesystem::path> paths);
    // Saving: the name typed, into the folder shown (asking before replacing).
    void save_pick();
    // After confirming Replace in save_pick(): re-checks off the window thread that target did not
    // become a folder meanwhile, then chooses it.
    void confirm_save_replace(const std::filesystem::path& folder_path,
                              const std::filesystem::path& target, const std::string& name);
    // Saving several: the names into folder (asking before replacing any).
    void save_files_into(const std::filesystem::path& folder);
    void save_files_mounted(const std::filesystem::path& folder,
                            std::vector<std::filesystem::path> paths,
                            std::vector<std::string> there);
    void cancel_pick();
    void apply_pick_filter();
    void update_pick_items();
    void sync_save_filter_from_name();
    void pick_item(std::size_t item, float x, float y);
    std::string pick_cursor_;  // folder + cursor name last seen (follow_pick_cursor)
    // F4: a terminal in the cursor's folder, else in the folder shown.
    void open_terminal();
    void rename(const std::shared_ptr<Folder>& folder, const std::string& from,
                const std::string& to);
    // The same as the public one, in folder: the one the batch rename card was opened for.
    void rename_entries(const std::shared_ptr<Folder>& folder, std::vector<fs::NameChange> changes);
    // F2's one name for the entries of folder called names, planned and done on a worker;
    // keep as plan_one_name()'s.
    void rename_several(const std::shared_ptr<Folder>& folder,
                        const std::vector<std::string>& names, std::string name, std::string keep);
    // A batch of renames by the user in folder done (or refused): the view follows the new names.
    void renamed_entries(const std::shared_ptr<Folder>& folder, const fs::PathsRenamed& result);
    // Entries can be renamed here: not in an archive or the trash, which say why.
    bool can_rename(const Folder& folder);
    [[nodiscard]] bool can_folder_with_selection(const Folder& folder) const;
    void make_new_folder(const std::filesystem::path& directory,
                         std::function<void(const std::string& name)> created);

    struct RenameTargets {
        std::vector<fs::RenameItem> items;  // in the view's order
        std::vector<std::string> entries;   // every name of the folder, hidden ones too
    };

    // Without entries for search results: reading them is for a worker (fs::paths_beside()).
    [[nodiscard]] static RenameTargets rename_targets(const Folder& folder,
                                                      const std::vector<std::string>& names);
    // A batch of renames done (or refused): recorded for Ctrl+Z as purpose, the thumbnails
    // following the names.
    void renamed(const fs::PathsRenamed& result, Purpose purpose);
    // What renamed() did: its undo, thumbnails and message.
    void keep_renamed(const fs::PathsRenamed& result, Purpose purpose);
    void transfer_progress(fs::TransferId id, const fs::TransferRequest& request,
                           const fs::TransferProgress& progress);
    void transfer_done(fs::TransferId id, const fs::TransferRequest& request,
                       const fs::TransferResult& result);

    // For the operations card.
    struct RetryOperation {
        fs::TransferRequest request;
        std::vector<fs::PlacedItem> failed;
        std::optional<std::uint64_t>
            empty_clipboard{};  // NOLINT(readability-redundant-member-init)
    };

    struct RecentOperation {
        FinishedOperation shown;
        std::uint64_t batch{0};
        std::shared_ptr<const RetryOperation> retry{};  // NOLINT(readability-redundant-member-init)
    };

    void remember_finished(std::string title, const fs::TransferRequest& request,
                           const fs::TransferResult& result, std::uint64_t batch, bool allow_retry,
                           std::optional<std::uint64_t> empty_clipboard = std::nullopt);
    void push_recent_operation(RecentOperation recent);
    void push_recent_operation(FinishedOperation finished);
    [[nodiscard]] std::optional<std::uint64_t> latest_retryable_operation() const noexcept;
    void clear_retry_for_batch(std::uint64_t batch);
    [[nodiscard]] std::size_t pending_retry_series() const noexcept;
    [[nodiscard]] bool retry_in_progress(std::uint64_t batch) const noexcept;
    void retry_next(std::uint64_t batch_id);
    void stop_retry_batch(std::uint64_t batch_id);
    void supersede_undo();
    void end_undoing();
    void count_operation(const fs::TransferRequest& request, const fs::TransferResult& result,
                         Folder::PickClock::time_point submitted, bool was_active);
    void cancel_operation_result();
    [[nodiscard]] bool busy_for_result() const;
    void flush_operations_done();
    [[nodiscard]] std::size_t pending_extract_archives() const noexcept;
    void extract_next(std::uint64_t batch_id);
    void stop_extract_batch(std::uint64_t batch_id);
    void sync_operations();
    [[nodiscard]] std::string transfer_summary() const;
    void set_initial_transfer_detail(std::string text);
    void update_transfer_bar();
    void confirm_exit(std::function<void()> action);
    [[nodiscard]] std::size_t pending_cleanups() const;
    [[nodiscard]] std::string quit_title() const;
    [[nodiscard]] std::string quit_detail() const;
    void sync_quit_confirm();
    void ask(const fs::Conflict& conflict, std::function<void(fs::Resolution)> answer);
    [[nodiscard]] bool overlay_open() const;
    bool take_key(const ui::KeyEvent& event, Clock::time_point now);
    void take_pointer(const ui::PointerEvent& event, Clock::time_point now);
    bool view_key(const ui::KeyEvent& event, Clock::time_point now);
    // A character or Backspace for the name being typed (issue #60).
    bool type_key(const ui::KeyEvent& event, Clock::time_point now);
    // A name is being typed in the folder shown (Escape drops it).
    [[nodiscard]] bool typing(Clock::time_point now) const;
    void stop_typing();
    void dispatch_pointer(const ui::PointerEvent& event, Clock::time_point now);
    // The callback the views and the sidebar set their resize arrows through.
    [[nodiscard]] std::function<void(ui::CursorShape)> resize_cursor();
    void update_cursor();
    void view_pointer(const ui::PointerEvent& event, Clock::time_point now);

    // Who gets the pointer: the view, the split divider/info, the sidebar or the breadcrumb.
    enum class Target : std::uint8_t {
        view,
        split_divider,
        split_info,
        sidebar,
        breadcrumb,
        path_entry,  // the breadcrumb's row while the path field is open
        status_bar,
        pick_bar,
        tabs,
        header
    };

    // Back and forward before the path: -1, 1, or 0 for neither.
    [[nodiscard]] int navigation_at(float x, float y) const;
    [[nodiscard]] bool can_travel(int direction) const;
    void navigation_pointer(const ui::PointerEvent& event);
    // Back and forward at the start of the row: the header or the path row.
    void draw_navigation(ui::Renderer& renderer, const ui::Rect& row, const theme::Palette& palette,
                         ui::IconSet& icons);

    void send_pointer(Target target, const ui::PointerEvent& event, Clock::time_point now);
    void draw_view(ui::Renderer& renderer, const ui::Rect& bounds, const theme::Palette& palette,
                   ui::IconSet& icons, Clock::time_point now);
    static void draw_pane(Pane& target, ui::Renderer& renderer, const ui::Rect& bounds,
                          const theme::Palette& palette, ui::IconSet& icons, Clock::time_point now);
    [[nodiscard]] static std::optional<ViewHit> pane_hit(const Pane& target, float x, float y);
    static void pane_pointer(Pane& target, const ui::PointerEvent& event, Clock::time_point now);
    [[nodiscard]] static bool pane_animating(const Pane& target);
    [[nodiscard]] bool pane_loading(const Pane& target) const;

    void activate_pane(bool secondary);
    void activate_pane_at(float x, float y);
    void close_split_pane(std::size_t index, bool keep_secondary);
    // A second pane on directory; the first stays the active one.
    void add_second_pane(const std::filesystem::path& directory);
    void split_new_tab(const std::filesystem::path& directory);  // when split_new_tabs_
    void sync_pane_info(Tab& tab) noexcept;
    void reset_split_drag() noexcept;
    [[nodiscard]] bool on_split_divider(float x, float y) const;
    [[nodiscard]] bool on_split_info_edge(float x, float y) const;
    void split_divider_pointer(const ui::PointerEvent& event);
    void split_info_pointer(const ui::PointerEvent& event, Clock::time_point now);
    template <typename Fn>
    void for_each_pane(const Fn& fn);
    [[nodiscard]] std::unique_ptr<Pane> make_pane(const Pane* from);
    [[nodiscard]] static std::string pane_title(const Pane& pane,
                                                const std::filesystem::path& home);

    // The names a command acts on: while Quick Look is open, only the file it shows (nothing if
    // the cursor has moved away); otherwise the selection, else the cursor's entry.
    [[nodiscard]] std::vector<std::string> targets(const Folder& folder) const;
    // The entries of folder whose names are in names, in the folder's order.
    [[nodiscard]] static std::vector<const fs::Entry*> named_entries(
        const Folder& folder, std::span<const std::string> names);
    [[nodiscard]] std::vector<MenuItem> entry_menu(const std::shared_ptr<Folder>& folder);
    [[nodiscard]] std::vector<MenuItem> folder_menu();
    // The actions that fit targets, in the file's order, those of one submenu together where
    // the first of them is; the first after a line. background: the folder's empty space (only
    // the actions with background, run on the folder).
    void add_actions(std::vector<MenuItem>& items, std::span<const ActionTarget> targets,
                     const std::vector<std::filesystem::path>& files,
                     const std::filesystem::path& directory, bool background);
    // The "Scripts" submenu, a line above it; nothing without scripts.
    void add_scripts(std::vector<MenuItem>& items, const std::vector<std::filesystem::path>& files,
                     const std::filesystem::path& directory);
    [[nodiscard]] MenuItem sort_menu();
    // A new pane at index at, its views wired to the window, sorted and filtered as the window is.
    Pane& add_pane(std::size_t at);
    // Whether another tab may open; if not, the status bar says so.
    bool room_for_tab();
    // Every tab in a menu at (x, y), the one shown marked.
    void open_tab_list(float x, float y);
    // A new tab on directory right after the one shown, which stays shown.
    void open_tab_behind(const std::filesystem::path& directory);
    // Before another pane is shown: what belongs to the one shown (Quick Look, a menu, a name
    // being edited, a press, a band, the pointer's hover) is let go.
    void leave_pane();
    // After: the view shown finds the pointer where it is.
    void enter_pane();
    // The folder a pane's view shows (the focused column's).
    [[nodiscard]] static std::shared_ptr<Folder> folder_of(const Pane& pane);

    core::EventLoop& loop_;
    core::WorkerPool& pool_;
    core::IdleTrim idle_trim_;
    std::function<void()> redraw_;
    std::optional<float> header_reserve_;  // set: Nordend's own header (set_window_header)
    ui::Rect header_{};                    // the header row, as last drawn; empty without one
    ui::Rect sidebar_top_{};               // the sidebar beside it
    ui::Rect back_{};
    ui::Rect forward_{};
    int navigation_hovered_{0};  // -1 back, 1 forward
    int navigation_pressed_{0};
    std::function<void(ui::CursorShape)> set_cursor_;
    OpenHandler open_;
    ChoicesHandler choices_;
    OpenWithHandler open_with_;
    SetDefaultHandler set_default_;
    TerminalHandler terminal_;
    std::vector<core::Config::Action> actions_;
    ActionHandler run_action_;
    std::vector<fs::Script> scripts_;
    ScriptHandler run_script_;
    FolderChooser folder_chooser_;
    std::optional<std::filesystem::path> templates_dir_;
    fs::PlaceSources place_sources_{
        fs::PlaceSources::from_environment()};  // read at start: where the templates folder is
                                                // found
    std::shared_ptr<const thumbs::Cache> thumbnail_cache_;  // null: no thumbnails
    Forgotten forget_pending_;
    bool forgetting_{false};
    core::CancelToken forget_job_;
    core::CancelToken closing_;               // cancelled when the browser goes
    std::unique_ptr<Thumbnails> thumbnails_;  // before the views that draw them
    InfoPane info_pane_;                      // the same: every view draws it
    fs::DirectoryWatcher& watcher_;
    std::shared_ptr<const fs::MimeDatabase> mime_;
    // Here, before the window's parts and the transfers: destroyed after them, as the views were.
    std::vector<Tab> tabs_;
    std::size_t active_{0};
    std::vector<ClosedTab> closed_tabs_;  // the last closed at the back
    QuickLook quick_look_;
    Sidebar sidebar_;
    Breadcrumb breadcrumb_;
    PathEntry path_entry_;
    TabBar tab_bar_;
    StatusBar status_bar_;
    TypeAhead type_ahead_;
    PickBar pick_bar_;
    ShortcutsOverlay shortcuts_;
    SettingsPanel settings_;
    NameEditor editor_;
    ConflictDialog conflict_;
    ConfirmDialog confirm_;
    ConfirmDialog quit_confirm_;

    struct UnlockRequest {
        std::string volume;
        std::string name;
        bool open{false};  // its folder, once mounted
    };

    UnlockRequest unlock_;
    std::vector<std::string> lock_pending_;  // being unlocked, locked or ejected
    PassphraseCard passphrase_;
    NetworkAuthCard network_auth_;
    RenamePanel rename_panel_;
    DiskUsagePanel disk_usage_panel_;
    OperationsPanel operations_panel_;
    ContextMenu menu_;
    CommandPalette palette_;
    std::vector<std::string> palette_recent_;
    std::unique_ptr<FileFinder> finder_;  // while finding files
    // What the palette's card is open for: commands (Ctrl+K), finding files (Ctrl+F), a name
    // pattern (Ctrl+S).
    enum class PaletteUse : std::uint8_t { commands, files, pattern };
    PaletteUse palette_use_{PaletteUse::commands};

    struct FoundAfter {
        std::filesystem::path folder;
        std::string name;
        FoundAction action{FoundAction::show};
    };

    std::optional<FoundAfter> found_after_;
    std::function<void()> quit_;
    std::function<void()> cancel_;
    std::function<void()> pending_exit_;
    std::optional<Pick> pick_;
    std::optional<std::filesystem::path> pick_asking_;  // the folder a save probe waits for
    std::string pick_ask_key_;
    std::uint64_t pick_ask_id_{0};
    core::CancelToken pick_ask_job_;
    Chosen chosen_;
    fs::Listing::Only only_;            // what the chooser's filter lets the views list
    std::uint64_t menu_generation_{0};  // a submenu found late fills only the menu it was for
    std::size_t menu_loads_{0};         // applications and templates being looked for
    std::vector<std::function<void()>> menu_loaders_;  // started once the menu is open
    ui::Rect view_area_{};                             // where the view was last drawn
    ui::Rect left_pane_area_{};
    ui::Rect right_pane_area_{};
    ui::Rect split_info_area_{};
    float view_width_{0.0F};  // of all panes, as last drawn
    float split_divider_x_{-1.0F};
    float split_info_edge_{-1.0F};
    bool split_divider_drag_{false};
    bool split_divider_hover_{false};

    struct SplitInfoDrag {
        float start_x{0.0F};
        float start_width{0.0F};
    };

    std::optional<SplitInfoDrag> split_info_drag_;
    bool split_info_edge_hover_{false};
    bool info_visible_{true};
    bool sidebar_visible_{true};
    bool show_hidden_{false};
    bool sidebar_drawn_{false};  // in the last draw: the window had room for it
    Target pointer_target_{Target::view};
    bool button_held_{false};  // since a press: the pointer stays with its target
    // The pointer's shape: a view's or the sidebar's resize arrow wins, otherwise what is under
    // the pointer (cursor_at); sent only when it changes.
    ui::CursorShape resize_cursor_{ui::CursorShape::standard};
    ui::CursorShape hover_cursor_{ui::CursorShape::standard};
    std::optional<ui::CursorShape> shown_cursor_;

    // The last pointer position, handed to the view that comes on screen.
    float pointer_x_{0.0F};
    float pointer_y_{0.0F};
    bool pointer_inside_{false};
    // False once destroyed: renames and new folders still on their way find out here.
    std::shared_ptr<bool> alive_{std::make_shared<bool>(true)};
    std::size_t operations_{0};   // new folders and renames on workers
    std::uint64_t next_pane_{1};  // Pane::serial
    std::size_t looking_{0};      // folders looked at on the watcher's thread before one opens

    // What Ctrl+C or Ctrl+X took.
    struct Clipboard {
        std::filesystem::path directory;
        std::vector<std::string> names;  // or paths below directory, from search results
        bool cut{false};
        bool archive{false};  // inside an archive: Ctrl+V extracts
    };

    Clipboard clipboard_;
    SystemClipboard system_;
    fs::SaveLimits save_limits_;

    DragAndDrop dnd_;
    Devices devices_;
    NetworkShares network_;

    struct ActiveNetworkConnect {
        std::uint64_t seq{0};
        NetworkShares::MountId mount_id{0};
        std::string label;
        std::string server;
        std::string scheme;
        bool open_after{false};
        bool new_tab{false};
        bool prompted_password{false};
        std::string last_password_prompt{};  // NOLINT(readability-redundant-member-init)
    };

    std::map<std::string, ActiveNetworkConnect> connecting_;  // keyed by sanitized URI
    std::uint64_t network_connect_seq_{0};
    std::vector<fs::Place> typed_shares_;  // opened from an address, until they are disconnected

    // A question gvfs asks while connecting a share. One share has the card until it is connected
    // or given up, so that what is typed for one server never reaches another.
    struct AuthPrompt {
        std::string uri;
        std::uint64_t seq{0};  // ActiveNetworkConnect::seq; 0 when no share has the card
        std::function<void()> show;
        NetworkShares::AnswerPassword password;
        NetworkShares::AnswerChoice choice;

        void abort();
    };

    AuthPrompt auth_;
    std::deque<AuthPrompt> auth_waiting_;

    struct MountedShareInfo {
        std::string label;
        bool is_device{false};
    };

    std::map<std::filesystem::path, MountedShareInfo> mounted_network_shares_;
    std::unordered_set<std::string> unmounting_network_;  // mount points being unmounted by us

    void network_place_menu(const fs::Place& place, float x, float y);
    void forget_typed_share(const std::string& uri);
    void ask_auth(AuthPrompt prompt);
    void end_auth(std::uint64_t seq);  // aborts what this connect still asks; the next one asks
    void sync_network_mounts();
    void mark_share_disconnected(const std::filesystem::path& mount_point,
                                 const std::string& label);
    void leave_unplugged_device(const std::filesystem::path& mount_point);
    void on_folder_settled(const std::shared_ptr<Folder>& folder);
    [[nodiscard]] static bool pane_on_mount(const Pane& target,
                                            const std::filesystem::path& normal_mp);
    [[nodiscard]] static std::string network_error_message(const NetworkShares::Error& error,
                                                           const std::string& label,
                                                           const std::string& scheme);
    // Leaves a folder on the disk at mount point before it goes: the view goes home.
    [[nodiscard]] bool is_locked_disk(const std::string& volume) const;
    void ask_passphrase(const fs::Place& place, bool open);
    void unlock_disk(std::string_view passphrase);
    // unlocked: the LUKS volume it comes from, locked again if mounting fails; or empty.
    void mount_volume(const std::string& volume, const std::string& name, bool open,
                      const std::string& unlocked);
    // Says nothing unless it fails.
    void lock_again(const std::string& encrypted, const std::string& name);
    void give_up_unlocking();
    // The lock failed: a quit that waited for it is dropped, so that its message is seen.
    void keep_open();
    // May run the exit that waited for it.
    void lock_settled(const std::string& encrypted);
    // Every folder this disk (or any partition on its drive) is mounted at.
    [[nodiscard]] std::vector<std::filesystem::path> disk_mounts(const fs::Place& place,
                                                                 bool whole_drive) const;
    // True when an active, paused or queued transfer uses one of them.
    [[nodiscard]] bool disk_busy(const fs::Place& place, bool whole_drive) const;
    // True when a file's SHA-256 was being added up there: it may stay open for a moment.
    bool leave_disk(const std::filesystem::path& mount_point);
    using DiskRequest = std::function<void(const std::string& volume, Devices::Done done)>;
    // again: asks once more, a moment later, when the disk is in use.
    void ask_disk(const DiskRequest& request, const std::string& volume, bool again,
                  const Devices::Done& done);
    std::optional<std::filesystem::path> bookmarks_file_;
    std::function<void()> places_reload_;
    std::deque<BookmarkChange> bookmark_changes_;
    bool bookmark_busy_{false};

    // A press on an entry, which may become a drag.
    struct Press {
        float x{0.0F};
        float y{0.0F};
        ViewHit hit;
        std::string name;  // of the entry pressed: its row may be another's by the time it moves
    };

    std::optional<Press> press_;

    // A press where a rubber band may start.
    struct BandPress {
        float x{0.0F};
        float y{0.0F};
        std::shared_ptr<Folder> folder;
        bool add{false};  // Ctrl: keep what is selected
    };

    std::optional<BandPress> band_press_;

    struct Band {
        std::shared_ptr<Folder> folder;
        float anchor_x{0.0F};  // where it started, in content points (BandLane)
        float anchor_y{0.0F};
        std::vector<std::string> base;  // selected before, kept (Ctrl)
        float x{0.0F};                  // the pointer, in the window
        float y{0.0F};
        // The cursor's entry and the anchor's once it is let go, from what it touches now.
        std::pair<std::string, std::string> corners;
        std::size_t selected{0};    // entries selected after it last changed them
        std::string cursor_before;  // the cursor's entry when it started; none: empty
    };

    std::optional<Band> band_;
    core::EventLoop::SourceId band_timer_{0};
    // The corners of the rows touched (indices into folder's entries) on the pointer's side and
    // the opposite one, by name.
    [[nodiscard]] std::pair<std::string, std::string> band_corners(
        const Folder& folder, std::span<const std::size_t> touched, bool down, bool right) const;
    // A band let go: the cursor to the corner it ended at, unless something else changed the
    // cursor or the selection meanwhile.
    void place_band_cursor(const Band& band);

    // Nordend's drag.
    struct Drag {
        std::filesystem::path directory;
        std::vector<std::string> names;
        std::string icon;          // the first entry's
        bool folders_only{false};  // every entry is a folder
        bool from_archive{false};  // dropped, it is extracted
        bool self_dropped{false};  // dropped onto Nordend itself
    };

    std::optional<Drag> drag_;
    DropMark drop_mark_;
    std::optional<DropTarget> drop_to_;  // as marked
    Hover hover_;
    bool open_on_drag_{core::config_key(core::ConfigKeyId::view_open_on_drag).default_bool};
    DragTimes drag_times_;
    float drop_x_{0.0F};  // the drag over the window, last seen
    float drop_y_{0.0F};
    std::optional<ListOffset> auto_scroll_at_;  // at the last tick
    float auto_scroll_{0.0F};                   // wheel notches per tick near an edge; 0: none
    core::EventLoop::SourceId auto_scroll_timer_{0};

    // For each transfer submitted and not done, in order (the queue's): its id, its batch, the
    // clipboard generation to empty after it (submit()), and its title for the operations card.
    struct Submitted {
        fs::TransferId id{0};
        std::uint64_t batch{0};
        std::optional<std::uint64_t> empty_clipboard;
        Folder::PickClock::time_point at;
        std::string title;
        std::vector<std::filesystem::path> paths;
        std::filesystem::path item_source;
        std::vector<std::string> item_names;
    };

    std::deque<Submitted> submitted_;
    // Letters pressed this soon after the conflict card came, or after another letter, are typing
    // that goes on, not an answer.
    static constexpr std::chrono::milliseconds kCardPause{700};
    static constexpr std::chrono::milliseconds kTypingPause{300};
    Clock::time_point typed_at_;
    Clock::time_point card_shown_at_;
    Clock::time_point answered_at_;
    std::optional<ConfirmDialog::Id> unpack_question_;
    OperationsDone operations_done_;
    std::chrono::steady_clock::time_point operation_started_;
    std::function<void(const OperationsDone&)> operations_done_handler_;

    struct PendingResultSelection {
        std::weak_ptr<Folder> folder;
        std::vector<std::string> names;
        Folder::PickClock::time_point started{};
    };

    core::CancelToken result_probe_job_;
    std::uint64_t result_probe_id_{0};
    bool result_probing_{false};
    std::optional<PendingResultSelection> pending_result_selection_;
    std::optional<fs::TransferId> active_transfer_;
    std::string active_detail_;
    float active_fraction_{-1.0F};
    bool active_uploading_{false};
    static constexpr std::size_t kMaxRecentOperations = 10;
    std::deque<RecentOperation> recent_operations_;
    std::uint64_t retry_ids_{0};

    struct ExtractSeries {
        std::vector<std::filesystem::path> archives;
        std::size_t next{0};
        std::size_t extracted{0};
        std::size_t files_done{0};
        std::uint64_t bytes_done{0};
        std::size_t renamed{0};
        bool listing{false};
        bool stopped{false};
        bool any_cancelled{false};
        bool submitted_any{false};
        std::optional<fs::TransferId> current_transfer{};
        core::CancelToken list_cancel{};
        Folder::PickClock::time_point started{};
        std::map<std::filesystem::path, std::vector<std::string>> arrived{};
        std::vector<FinishedOperation> deferred_recent{};
        std::vector<std::string> problems{};
        bool any_error{false};

        [[nodiscard]] bool many() const noexcept { return archives.size() > 1; }
    };

    struct RetrySeries {
        std::uint64_t retry_of{0};
        std::string title;
        std::shared_ptr<const RetryOperation> source;
        std::vector<fs::TransferRequest> requests{};
        std::size_t next{0};
        bool preparing{true};
        bool stopped{false};
        bool was_active{false};
        std::optional<fs::TransferId> current_transfer{};
        Folder::PickClock::time_point started{};
        fs::TransferResult combined{};
        bool failed_overflow{false};
        std::map<std::filesystem::path, std::vector<std::string>> arrived{};
    };

    struct Batch {
        Purpose purpose{Purpose::user};
        FileOperation::Kind kind{FileOperation::Kind::copy};
        std::size_t pending{0};
        std::vector<fs::PlacedItem> items;
        std::vector<std::filesystem::path> strangers{};
        std::vector<std::filesystem::path> settled{};
        std::vector<fs::PlacedItem> left{};
        std::size_t replaced{0};
        std::vector<fs::KeptFile> kept{};
        std::vector<fs::ChangedName> changed_names{};
        std::size_t changed_names_lost{0};
        std::optional<ExtractSeries> extract{};
        std::optional<RetrySeries> retry{};
        std::filesystem::path created_folder{};      // NOLINT(readability-redundant-member-init)
        std::weak_ptr<Folder> created_parent{};      // NOLINT(readability-redundant-member-init)
        Folder::PickClock::time_point created_at{};  // NOLINT(readability-redundant-member-init)
        bool cancelled{false};
        bool failed{false};   // something could not be done, or it was stopped
        bool no_undo{false};  // copied onto an rclone mount (TransferResult::no_undo)
        std::shared_ptr<fs::UndoBatch> undo{};  // of an undo or a redo
    };

    void finish_batch(std::map<std::uint64_t, Batch>::iterator batch);
    void remove_empty_folder(std::filesystem::path folder, std::function<void()> done = {});

    std::map<std::uint64_t, Batch> batches_;
    std::uint64_t batch_ids_{0};
    std::optional<FileOperation> undo_;  // what Ctrl+Z undoes
    std::uint64_t undo_batch_{0};        // batch group of undo_ (0: none or non-transfer)
    std::uint64_t undoing_batch_{0};     // batch group of the undo currently running
    std::optional<FileOperation> superseded_undo_;
    std::optional<FileOperation> redo_;  // what Ctrl+Shift+Z undoes again
    bool undoing_{false};                // an undo or redo on its way
    bool superseded_{false};             // an operation done meanwhile is what Ctrl+Z undoes
    std::size_t undo_replaced_{0};       // the undo on its way left these replaced files
    std::size_t undo_back_{0};           // it brought these back
    std::size_t undo_gone_{0};           // these are no longer in the trash
    std::size_t undo_names_left_{0};     // and these names it could not give back
    // NameEditor session whose first rename updates undo_'s created_folder in place.
    std::optional<std::uint64_t> folder_rename_session_;
    std::filesystem::path home_trash_;
    std::vector<std::filesystem::path> extra_trashes_;
    std::vector<fs::Place> places_;
    // Pending one-shot cursor follow after repointing a bookmark, applied on the next new places.
    std::filesystem::path sidebar_follow_;
    std::uint64_t sidebar_follow_moves_{0};
    core::CancelToken sidebar_space_job_;
    bool sidebar_space_running_{false};
    bool sidebar_space_again_{false};
    core::CancelToken link_target_job_;
    fs::SidebarRules sidebar_rules_;  // config.toml's
    fs::SidebarRules sidebar_menu_;   // the menu's, over config.toml's
    bool per_folder_{false};
    bool alternate_rows_{false};
    bool split_new_tabs_{false};
    State::FolderViews folder_views_;
    // With per_folder: the order chosen last, for folders with no order of their own.
    fs::SortKey chosen_sort_{fs::SortKey::name};
    bool chosen_descending_{false};
    fs::DirectoryModel trash_model_;  // every trash, for the sidebar's icon
    bool trash_full_{false};
    CutMarks cut_marks_;
    std::optional<fs::Resolution> for_the_rest_;
    // The card it was given on asked about a folder: a Merge for the rest merges folders, and
    // never replaces the files met inside them (those are asked), nor a Replace merges.
    bool for_the_rest_folder_{false};
    bool for_the_rest_kept_{false};   // the replaced files go to the trash
    bool for_the_rest_empty_{false};  // Conflict::leaves_empty

    // The delete the card asks about.
    struct PendingErase {
        std::uint64_t id{0};
        ConfirmDialog::Id confirm_id{0};
        fs::TransferRequest request;
        bool planned{false};          // added up: request is complete (empty_trash: its trashes)
        bool confirmed{false};        // submitted once planned
        std::function<void()> after;  // as it is submitted: the cursor off what goes
    };

    std::optional<PendingErase> erase_;
    std::uint64_t erase_ids_{0};  // the running transfer's "the same for the rest"

    // Where the rate is measured from: a time and the bytes copied by then (after a question the
    // rate starts again).
    struct RateStart {
        std::chrono::steady_clock::time_point time;
        std::uint64_t bytes{0};
    };

    std::optional<RateStart> copy_started_;
    // Last: its thread stops first, while everything its callbacks touch is still there.
    fs::TransferQueue transfers_;
};

}  // namespace nordend::views
