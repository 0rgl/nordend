// The command palette's items (ROADMAP 8a): what Browser offers through Ctrl+K.

#include <algorithm>
#include <array>
#include <cstddef>
#include <filesystem>
#include <format>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>
#include <xkbcommon/xkbcommon-keysyms.h>
#include <xkbcommon/xkbcommon.h>

#include "draw_helpers.hpp"
#include "nordend/core/i18n.hpp"
#include "nordend/ui/seat.hpp"
#include "nordend/views/browser.hpp"
#include "nordend/views/command_palette.hpp"
#include "nordend/views/shortcuts.hpp"

namespace nordend::views {
namespace {

// The keys shown for a command: its shortcut line's first chord ("Alt+←" of "Alt+←  Alt+→").
std::string first_chord(Command command) {
    std::string keys = keys_for(command);
    if (const std::size_t gap = keys.find("  "); gap != std::string::npos) {
        keys.resize(gap);
    }
    return keys;
}

bool same_ascii_ci(std::string_view a, std::string_view b) noexcept {
    const auto lower = [](char c) {
        return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
    };
    return a.size() == b.size() &&
           std::ranges::equal(a, b, [&](char x, char y) { return lower(x) == lower(y); });
}

struct ShareEntry {
    std::string label;
    fs::NetworkShareInfo info;
};

std::vector<std::string> share_details_for(const std::vector<fs::Place>& places) {
    std::vector<std::string> details(places.size());
    std::vector<ShareEntry> entries(places.size());
    for (std::size_t i = 0; i < places.size(); ++i) {
        if (places[i].section != fs::Place::Section::network) {
            continue;
        }
        fs::NetworkShareInfo parsed = fs::network_share_info(
            places[i].network.uri, places[i].network.scheme, places[i].network.host);
        parsed.host = sanitize_untrusted_text(parsed.host);
        parsed.user = sanitize_untrusted_text(parsed.user);
        parsed.folder = sanitize_untrusted_text(parsed.folder);
        entries[i] = {.label = sanitize_untrusted_text(place_label(places[i])),
                      .info = std::move(parsed)};
    }
    for (std::size_t i = 0; i < places.size(); ++i) {
        if (places[i].section != fs::Place::Section::network) {
            continue;
        }
        const ShareEntry& cur = entries[i];
        bool diff_user = false;
        bool diff_folder = false;
        for (std::size_t j = 0; j < places.size(); ++j) {
            if (j == i || places[j].section != fs::Place::Section::network) {
                continue;
            }
            const ShareEntry& other = entries[j];
            if (other.label == cur.label && other.info.kind == cur.info.kind &&
                same_ascii_ci(other.info.host, cur.info.host)) {
                if (other.info.user != cur.info.user) {
                    diff_user = true;
                }
                if (other.info.folder != cur.info.folder) {
                    diff_folder = true;
                }
            }
        }
        std::string server = cur.info.host;
        if (diff_user && !cur.info.user.empty()) {
            server = server.empty() ? cur.info.user : cur.info.user + "@" + server;
        }
        if (diff_folder && !cur.info.folder.empty()) {
            server = server.empty() ? cur.info.folder : server + "/" + cur.info.folder;
        }
        if (!cur.info.kind.empty() && !server.empty()) {
            details[i] = std::format("{}, {}", cur.info.kind, server);
        } else if (!cur.info.kind.empty()) {
            details[i] = cur.info.kind;
        } else {
            details[i] = std::move(server);
        }
    }
    return details;
}

}  // namespace

void Browser::open_palette() {
    menu_.close();
    shortcuts_.close();
    operations_panel_.close();
    palette_use_ = PaletteUse::commands;
    palette_.open(palette_items(), palette_recent_, core::tr("Type a command, a place or a tab"));
}

std::vector<PaletteItem> Browser::palette_items() {
    std::vector<PaletteItem> items;
    const auto add = [&items](std::string id, std::string label, std::string keys,
                              std::function<void()> action, bool remember = true,
                              std::string detail = {}) {
        items.push_back({.id = std::move(id),
                         .label = std::move(label),
                         .keys = std::move(keys),
                         .remember = remember,
                         .action = std::move(action),
                         .path = false,
                         .quick_look = {},
                         .open = {},
                         .detail = std::move(detail)});
    };
    // A command goes the way its key goes: through run().
    const auto command = [&](Command which, const char* id, std::string label) {
        add(std::string{"command:"} + id, std::move(label), first_chord(which),
            [this, which] { run(which, Clock::now()); });
    };
    // A key the view handles itself (zoom, select all, parent): the same key, sent to it.
    const auto view_command = [&](const char* id, std::string label, std::string keys,
                                  xkb_keysym_t keysym, ui::Modifiers modifiers) {
        add(std::string{"view:"} + id, std::move(label), std::move(keys),
            [this, keysym, modifiers] {
                ui::KeyEvent event;
                event.keysym = keysym;
                event.modifiers = modifiers;
                view_key(event, Clock::now());
            });
    };

    const std::shared_ptr<Folder> folder = current_folder();
    const bool in_trash = folder && folder->is_trash();
    const std::vector<std::string> names = folder ? targets(*folder) : std::vector<std::string>{};
    const fs::Entry* const cursor = folder ? folder->cursor_entry() : nullptr;
    const fs::Entry* const target_cursor =
        quick_look_.is_open() && names.empty() ? nullptr : cursor;
    const bool results = folder && folder->is_search();
    const bool on_phone = folder && folder->is_phone();
    const bool editable = folder && !in_trash && !results && !folder->is_archive() && !on_phone;
    const bool changeable = editable || results;

    // Opening and moving.
    if (target_cursor != nullptr) {
        add("command:open", core::tr("Open"), "Enter", [this] {
            if (quick_look_.is_open()) {
                open_shown(Clock::now());
                return;
            }
            ui::KeyEvent enter;
            enter.keysym = XKB_KEY_Return;
            view_key(enter, Clock::now());
        });
    }
    if (target_cursor != nullptr && !in_trash && !folder->is_archive() && choices_ && open_with_) {
        add("command:open_with", core::tr("Open With…"), "", [this] { open_with_palette(); });
    }
    if (can_set_default_app(folder)) {
        add("command:set_default", core::tr("Set Default Application…"), "",
            [this] { set_default_palette(); });
    }
    if (folder && !in_trash && !names.empty()) {
        std::vector<std::filesystem::path> folders;
        for (const fs::Entry* const entry : named_entries(*folder, names)) {
            if (entry->is_directory()) {
                folders.push_back(folder->path_of(*entry));
            }
        }
        if (!folders.empty() && folders.size() == names.size()) {
            add("command:open_tab",
                core::trn("Open in New Tab", "Open in New Tabs", folders.size()), "",
                [this, folders] { open_tabs(folders); });
        }
    }
    if (changeable && terminal_) {
        command(Command::open_terminal, "open_terminal", core::tr("Open in Terminal"));
    }
    if (folder) {
        command(Command::copy_path, "copy_path", core::tr("Copy Path"));
    }
    if (folder) {
        command(Command::path_entry, "path_entry", core::tr("Go to Path…"));
        add("command:connect_server", core::tr("Connect to Server…"), "",
            [this] { open_connect_entry(); });
    }
    if (folder && !above(folder->path()).folder.empty()) {
        view_command("parent", core::tr("Go to Parent Folder"), "Alt+↑", XKB_KEY_Up, {.alt = true});
    }
    if (pane().here > 0) {
        command(Command::back, "back", core::tr("Go Back"));
    }
    if (pane().here + 1 < pane().history.size()) {
        add("command:forward", core::tr("Go Forward"), "Alt+→",
            [this] { run(Command::forward, Clock::now()); });
    }

    // Files.
    if (editable) {
        command(Command::new_folder, "new_folder", core::tr("New Folder"));
        command(Command::new_file, "new_file", core::tr("New Empty File"));
    }
    if (results && target_cursor != nullptr) {
        add("command:show_in_folder", core::tr("Show in Folder"), "",
            [this, path = folder->path_of(*target_cursor)] { show_items({path}, false); });
    }
    if (results) {
        command(Command::refresh, "refresh", core::tr("Search Again"));
    }
    if (!names.empty() && !in_trash) {
        command(Command::copy, "copy", core::tr("Copy"));
        if (!on_phone) {
            command(Command::cut, "cut", core::tr("Cut"));
        }
    }
    if (!names.empty() && can_folder_with_selection(*folder)) {
        add("command:new_folder_with_selection", core::tr("New Folder with Selection"), "",
            [this] { new_folder_with_selection(); });
    }
    if (!names.empty() && editable && folder->is_writable()) {
        add("command:create_link", core::tr("Create Link"), "", [this] { create_links(); });
    }
    if (can_go_to_link_target()) {
        add("command:go_to_link_target", core::tr("Go to Link Target"), "",
            [this] { go_to_link_target(); });
    }
    if (editable && can_paste()) {
        command(Command::paste, "paste", core::tr("Paste"));
    }
    if (changeable && !names.empty()) {
        command(Command::rename, "rename", core::tr("Rename…"));
        command(Command::batch_rename, "batch_rename", core::tr("Batch Rename…"));
    }
    if (folder && !on_phone) {
        if (const RunningTargets running = running_targets(*folder); !running.files.empty()) {
            const bool stop = running.all_run;
            add("command:running",
                stop ? core::tr("Stop Running as Program") : core::tr("Allow Running as Program"),
                "", [this, stop] { set_running(!stop); });
        }
    }
    if (!names.empty() && !in_trash && !on_phone) {
        command(Command::trash, "trash",
                deletes_from_server(*folder) ? core::tr("Delete from Server…")
                                             : core::tr("Move to Trash"));
    }
    if (!names.empty() && !on_phone) {
        command(Command::erase, "erase", core::tr("Delete Permanently…"));
    }
    if (!names.empty() && in_trash) {
        add("command:restore", core::tr("Restore"), "", [this] { restore(); });
    }
    add("command:empty_trash", core::tr("Empty Trash…"), "", [this] { empty_trash(); });
    if (undo_) {
        command(Command::undo, "undo", core::tr("Undo"));
    }
    if (redo_) {
        command(Command::redo, "redo", core::tr("Redo"));
    }
    if (transfers_.pending() > 0) {
        add("command:pause_transfer",
            transfers_.paused() ? core::tr("Resume the Transfer") : core::tr("Pause the Transfer"),
            "", [this] { toggle_pause_transfer(); });
    }
    if (transfers_pending() > 0) {
        command(Command::stop_transfer, "stop_transfer", core::tr("Stop the Transfer"));
    }
    if (const std::optional<std::uint64_t> retry_id = latest_retryable_operation()) {
        add("command:retry_failed", core::tr("Retry Failed Files"), "",
            [this, id = *retry_id] { retry_operation(id); });
    }
    if (!pick_ || transfers_pending() > 0 || !recent_operations_.empty()) {
        add("command:operations", core::tr("Operations Queue"), "", [this] { open_operations(); });
    }
    if (folder) {
        view_command("select_all", core::tr("Select All"), "Ctrl+A", XKB_KEY_a, {.ctrl = true});
        view_command("invert_selection", core::tr("Invert Selection"), "Ctrl+Shift+I", XKB_KEY_I,
                     {.ctrl = true, .shift = true});
    }
    if (folder && !(pick_ && pick_->save)) {
        command(Command::select_pattern, "select_pattern", core::tr("Select by Pattern…"));
    }
    if (editable) {
        command(Command::add_bookmark, "add_bookmark", core::tr("Add to Sidebar"));
    }
    if (editable && !pick_) {
        add("command:disk_usage", core::tr("Disk Usage…"), "",
            [this, path = folder->path()] { open_disk_usage(path); });
    }

    // Views.
    if (pane().mode != Mode::columns) {
        command(Command::columns_view, "columns_view", core::tr("Show Columns"));
    }
    if (pane().mode != Mode::grid) {
        command(Command::grid_view, "grid_view", core::tr("Show Grid"));
    }
    if (pane().mode != Mode::details) {
        command(Command::details_view, "details_view", core::tr("Show Details"));
    }
    if (cursor != nullptr || quick_look_.is_open()) {
        command(Command::quick_look, "quick_look",
                quick_look_.is_open() ? core::tr("Close Quick Look") : core::tr("Quick Look"));
    }
    if (folder && InfoPane::can_sum(*folder) && info_fits()) {
        add("command:sha256", core::tr("Calculate SHA-256"), "", [this] {
            if (pane().mode != Mode::columns || is_split()) {
                set_info_visible(true);
            }
            if (const std::shared_ptr<Folder> shown = current_folder()) {
                info_pane_.start_sum(*shown);
            }
        });
    }
    if (pane().mode != Mode::columns || is_split()) {  // single-pane columns always show it
        command(Command::toggle_info, "toggle_info",
                info_visible_ ? core::tr("Hide Info Pane") : core::tr("Show Info Pane"));
    }
    if (!pick_) {
        command(Command::toggle_split, "toggle_split",
                is_split() ? core::tr("Close Split View") : core::tr("Split View"));
        if (is_split()) {
            command(Command::switch_pane, "switch_pane", core::tr("Switch Pane"));
            add("command:swap_panes", core::tr("Swap Panes"), "", [this] { swap_panes(); });
            if (folder) {
                add("command:same_other_pane", core::tr("Open Same Folder in Other Pane"), "",
                    [this] { open_same_in_other_pane(); });
                if (std::shared_ptr<const OtherPaneTransfer> other = other_pane_transfer(*folder)) {
                    add("command:copy_other_pane", core::tr("Copy to Other Pane"), "",
                        [this, other] { transfer_to_other_pane(*other, false); });
                    if (other->can_move) {
                        add("command:move_other_pane", core::tr("Move to Other Pane"), "",
                            [this, plan = std::move(other)] {
                                transfer_to_other_pane(*plan, true);
                            });
                    }
                }
            }
        }
    }
    command(Command::toggle_sidebar, "toggle_sidebar",
            sidebar_visible_ ? core::tr("Hide Sidebar") : core::tr("Show Sidebar"));
    command(Command::focus_sidebar, "focus_sidebar",
            sidebar_.focused() ? core::tr("Back to the View") : core::tr("Move to the Sidebar"));
    command(Command::toggle_hidden, "toggle_hidden",
            show_hidden_ ? core::tr("Hide Hidden Files") : core::tr("Show Hidden Files"));
    const fs::SortOrder& order = sort_order();

    struct SortChoice {
        fs::SortKey key;
        const char* id;
        const char* label;
    };

    constexpr std::array<SortChoice, 5> sort_keys{{
        {.key = fs::SortKey::name, .id = "sort:name", .label = core::translatable("Sort by Name")},
        {.key = fs::SortKey::size, .id = "sort:size", .label = core::translatable("Sort by Size")},
        {.key = fs::SortKey::modified,
         .id = "sort:modified",
         .label = core::translatable("Sort by Modified")},
        {.key = fs::SortKey::type, .id = "sort:type", .label = core::translatable("Sort by Type")},
        {.key = fs::SortKey::folder,
         .id = "sort:folder",
         .label = core::translatable("Sort by Folder")},
    }};
    const fs::SortKey shown = shown_sort(order, folder.get());
    for (const SortChoice& choice : sort_keys) {
        if (shown != choice.key && (results || choice.key != fs::SortKey::folder)) {
            add(choice.id, core::tr(choice.label), "",
                [this, key = choice.key] { choose_sort(key, sort_order().descending); });
        }
    }
    if (order.descending) {
        add("sort:ascending", core::tr("Sort Ascending"), "",
            [this] { choose_sort(sort_order().key, false); });
    } else {
        add("sort:descending", core::tr("Sort Descending"), "",
            [this] { choose_sort(sort_order().key, true); });
    }
    if (has_folder_view()) {
        add("forget_folder_view", core::tr("Forget This Folder's View"), "",
            [this] { forget_folder_view(); });
    }
    if (folder) {
        view_command("zoom_in", core::tr("Zoom In"), "Ctrl++", XKB_KEY_plus, {.ctrl = true});
        view_command("zoom_out", core::tr("Zoom Out"), "Ctrl+−", XKB_KEY_minus, {.ctrl = true});
        view_command("zoom_reset", core::tr("Usual Size"), "Ctrl+0", XKB_KEY_0, {.ctrl = true});
    }

    // Tabs.
    command(Command::new_tab, "new_tab", core::tr("New Tab"));
    if (!closed_tabs_.empty()) {
        command(Command::reopen_tab, "reopen_tab", core::tr("Reopen Closed Tab"));
    }
    if (tabs_.size() > 1) {
        command(Command::close_tab, "close_tab", core::tr("Close Tab"));
        command(Command::next_tab, "next_tab", core::tr("Next Tab"));
        command(Command::previous_tab, "previous_tab", core::tr("Previous Tab"));
        const std::vector<std::string> titles = tab_titles();
        for (std::size_t i = 0; i < tabs_.size(); ++i) {
            if (i == active_) {
                continue;
            }
            add(
                std::format("tab:{}", i), core::trf("Tab {}: {}", i + 1, titles[i]),
                i < 9 ? std::format("Alt+{}", i + 1) : std::string{}, [this, i] { select_tab(i); },
                false);
        }
    }

    // Places, as the sidebar lists them.
    const std::vector<std::string> share_details = share_details_for(places_);
    for (std::size_t i = 0; i < places_.size(); ++i) {
        const fs::Place& place = places_[i];
        const bool is_network = place.section == fs::Place::Section::network;
        const std::string label =
            is_network ? sanitize_untrusted_text(place_label(place)) : place_label(place);
        const std::string& detail = share_details[i];
        const std::string where =
            is_network ? place.network.uri
                       : (place.is_gvfs_device()
                              ? (!place.network.uri.empty() ? place.network.uri : place.disk.uuid)
                              : (place.path.empty() ? place.disk.volume : place.path.string()));
        add(
            "go:" + where, core::trf("Go to {}", label), "", [this, place] { open_place(place); },
            true, detail);
        if ((is_network || place.is_gvfs_device()) && place.network.mounted) {
            add(
                "disconnect:" + place.network.uri, core::trf("Disconnect {}", label), "",
                [this, place] { unmount_network_place(place); }, true, detail);
        }
        if (is_network && place.network.bookmarked) {
            add(
                "remove_network:" + place.network.uri, core::trf("Remove {} from Sidebar", label),
                "", [this, uri = place.network.uri] { remove_network_from_sidebar(uri); }, true,
                detail);
        }
        if (place.section == fs::Place::Section::drives && !place.disk.encrypted.empty()) {
            add("lock:" + place.disk.volume, core::trf("Lock {}", label), "",
                [this, place] { lock_place(place); });
        }
        if (place.section == fs::Place::Section::drives && place.disk.mounted &&
            !place.disk.volume.empty()) {
            add("eject:" + place.disk.volume,
                place.disk.ejectable ? core::trf("Eject {}", label)
                                     : core::trf("Unmount {}", label),
                "", [this, place] {
                    if (place.disk.ejectable) {
                        eject_place(place);
                    } else {
                        unmount_place(place);
                    }
                });
        }
    }

    // What the sidebar's menu hid, by its label while it is there (a disk unplugged: its name).
    const auto hidden_label = [this](const std::string& name) {
        const auto found = std::ranges::find_if(
            places_, [&name](const fs::Place& place) { return sidebar_name(place) == name; });
        return found != places_.end() ? place_label(*found) : name;
    };
    for (const std::string& name :
         pick_ ? std::vector<std::string>{} : sidebar_menu_.places_hidden) {
        add("show_in_sidebar:" + name, core::trf("Show in Sidebar: {}", hidden_label(name)), "",
            [this, name] { show_in_sidebar(name); });
    }
    for (const std::string& name :
         pick_ ? std::vector<std::string>{} : sidebar_menu_.drives_hidden) {
        add("show_in_sidebar:" + name, core::trf("Show in Sidebar: {}", hidden_label(name)), "",
            [this, name] { show_in_sidebar(name); });
    }
    if (!pick_ && (!sidebar_menu_.places_order.empty() || !sidebar_menu_.drives_order.empty())) {
        add("reset_sidebar_order", core::tr("Reset Sidebar Order"), "",
            [this] { reset_sidebar_order(); });
    }

    // Nordend.
    if (folder && !in_trash) {
        command(Command::find_files, "find_files", core::tr("Find Files…"));
    }
    command(Command::show_shortcuts, "show_shortcuts", core::tr("Keyboard Shortcuts"));
    if (!pick_ && settings_.available()) {
        command(Command::show_settings, "show_settings", core::tr("Settings"));
    }
    if (quit_) {
        add("command:quit", core::tr("Quit"), "Ctrl+Q", [this] { request_quit(); });
    }
    return items;
}

void Browser::open_with_palette() {
    const std::shared_ptr<Folder> folder = current_folder();
    const fs::Entry* const cursor = folder ? folder->cursor_entry() : nullptr;
    if (!folder || folder->is_trash() || folder->is_archive() || cursor == nullptr || !choices_ ||
        !open_with_) {
        return;
    }
    // What it would open: the selected entries of the cursor's kind, else the cursor's (as the
    // context menu's "Open With").
    const std::vector<std::string> names = targets(*folder);
    if (names.empty()) {
        return;
    }
    std::vector<fs::Entry> files;
    for (const fs::Entry* const entry : named_entries(*folder, names)) {
        if (entry->is_directory() == cursor->is_directory()) {
            fs::Entry typed = *entry;
            typed.mime = folder->mime_of(*entry);
            files.push_back(std::move(typed));
        }
    }
    fs::Entry typed = *cursor;
    typed.mime = folder->mime_of(*cursor);
    ++menu_loads_;
    choices_(folder->base(), std::move(typed),
             [this, alive = alive_, directory = folder->base(),
              files = std::move(files)](const AppChoices& found) {
                 if (!*alive) {
                     return;
                 }
                 --menu_loads_;
                 if (palette_.is_open() || menu_.is_open()) {
                     return;  // something else meanwhile
                 }
                 std::vector<PaletteItem> items;
                 items.reserve(found.apps.size());
                 for (const AppChoice& app : found.apps) {
                     items.push_back(
                         {.id = "open_with:" + app.id,
                          .label = app.is_default ? core::trf("{} (default)", app.name) : app.name,
                          .keys = {},
                          .remember = false,
                          .action = [this, directory, files,
                                     id = app.id] { open_with_(directory, files, id); },
                          .path = false,
                          .quick_look = {},
                          .open = {}});
                 }
                 if (items.empty()) {
                     show_message(core::tr("No applications open it"), false);
                     return;
                 }
                 palette_.open(std::move(items), {}, core::tr("Open with…"));
             });
}

bool Browser::can_set_default_app(const std::shared_ptr<Folder>& folder) const {
    if (!folder || pick_ || folder->is_trash() || folder->is_archive() || !choices_ ||
        !set_default_) {
        return false;
    }
    const fs::Entry* const cursor = folder->cursor_entry();
    if (cursor == nullptr || cursor->is_directory()) {
        return false;
    }
    if (quick_look_.is_open()) {
        return cursor->name == quick_look_.shown();
    }
    if (folder->selected_count() == 0 ||
        (folder->selected_count() == 1 && folder->is_selected(cursor->name))) {
        return true;
    }
    const auto effective_mime = [this, &folder](const fs::Entry& entry) -> fs::MimeId {
        if (entry.is_directory()) {
            return fs::MimeDatabase::kDirectory;
        }
        fs::MimeId mime = folder->mime_of(entry);
        if (mime == fs::kUnknownMime) {
            const fs::MimeDatabase::NameMatch match = mime_->by_name(entry.name);
            if (!match.certain) {
                return fs::kUnknownMime;
            }
            mime = match.mime;
        }
        return mime_->to_open(mime, entry.name);
    };
    const fs::MimeId cursor_mime = effective_mime(*cursor);
    if (cursor_mime == fs::kUnknownMime) {
        return false;
    }
    return std::ranges::all_of(folder->entries(), [&](const fs::Entry& entry) {
        return !folder->is_selected(entry.name) || effective_mime(entry) == cursor_mime;
    });
}

void Browser::set_default_palette() {
    const std::shared_ptr<Folder> folder = current_folder();
    if (!can_set_default_app(folder)) {
        return;
    }
    const fs::Entry* const cursor = folder->cursor_entry();
    fs::Entry typed = *cursor;
    typed.mime = folder->mime_of(*cursor);
    ++menu_loads_;
    choices_(folder->base(), std::move(typed), [this, alive = alive_](const AppChoices& found) {
        if (!*alive) {
            return;
        }
        --menu_loads_;
        // Leave Quick Look allowed (Ctrl+K works over it), but do not open over any modal
        // dialog, menu, inline editor or path bar that appeared while loading choices.
        if (quit_confirm_.is_open() || passphrase_.is_open() || conflict_.is_open() ||
            confirm_.is_open() || rename_panel_.is_open() || disk_usage_panel_.is_open() ||
            operations_panel_.is_open() || palette_.is_open() || menu_.is_open() ||
            shortcuts_.is_open() || path_entry_.active() || editor_.active()) {
            return;
        }
        open_set_default_palette(found.mime, found.apps);
    });
}

void Browser::open_set_default_palette(const std::string& mime,
                                       const std::vector<AppChoice>& apps) {
    if (pick_ || !set_default_) {
        return;
    }
    std::vector<PaletteItem> items;
    items.reserve(apps.size());
    for (const AppChoice& app : apps) {
        items.push_back({.id = "set_default:" + app.id,
                         .label = app.is_default ? core::trf("{} (default)", app.name) : app.name,
                         .keys = {},
                         .remember = false,
                         .action = [this, mime, id = app.id] { set_default_(mime, id); },
                         .path = false,
                         .quick_look = {},
                         .open = {}});
    }
    if (items.empty()) {
        show_message(core::tr("No applications open it"), false);
        return;
    }
    if (mime.empty()) {
        show_message(core::tr("Could not determine the file's type"), true);
        return;
    }
    menu_.close();
    shortcuts_.close();
    operations_panel_.close();
    palette_use_ = PaletteUse::commands;
    finder_.reset();
    palette_.open(std::move(items), {}, core::trf("Set default for {}…", mime));
}

void Browser::open_finder() {
    const std::shared_ptr<Folder> folder = current_folder();
    if (!folder) {
        return;
    }
    if (folder->is_trash()) {
        show_message(core::tr("Files are not looked for in the trash"), false);
        return;
    }
    if (folder->is_archive()) {
        show_message(core::tr("Files are not looked for inside an archive"), false);
        return;
    }
    menu_.close();
    shortcuts_.close();
    palette_.close();
    palette_use_ = PaletteUse::files;
    finder_ = std::make_unique<FileFinder>(pool_, [this] { refresh_found(); });
    const std::filesystem::path root = folder->base();
    std::string name = root.filename().string();
    if (name.empty()) {
        name = root.string();  // "/"
    }
    palette_.open_external(core::trf("Find in {}", name), [this](const std::string& query) {
        if (finder_) {
            finder_->set_query(query);
            palette_.set_results_pending(finder_->replacing());
            if (!pick_) {
                offer_results(query);
            }
        }
    });
    finder_->start(root, show_hidden_);
    refresh_found();
}

void Browser::offer_results(const std::string& query) {
    PaletteItem all;
    if (!fs::NameQuery{query}.empty()) {
        all.id = "find:all";
        all.label = core::tr("Show All Results");
        all.keys = "Ctrl+Enter";
        all.action = [this, path = fs::search_path(finder_->root(), query)] {
            quick_look_.close();
            open(path);
        };
    }
    palette_.set_more(std::move(all));
}

void Browser::open_pattern() {
    const std::shared_ptr<Folder> folder = current_folder();
    if (!folder) {
        return;
    }
    if (pick_ && pick_->save) {
        show_message(core::tr("Nothing is selected by name while saving"), false);
        return;
    }
    quick_look_.close();  // the cursor may move: Quick Look would no longer show it
    menu_.close();
    shortcuts_.close();
    palette_.close();
    palette_use_ = PaletteUse::pattern;
    palette_.open_external(core::tr("Select by name: *.ORF, IMG_00??.*"),
                           [this](const std::string& typed) { refresh_pattern(typed); });
    refresh_pattern({});
}

void Browser::refresh_pattern(const std::string& typed) {
    const std::shared_ptr<Folder> folder = current_folder();
    if (!folder || palette_use_ != PaletteUse::pattern) {
        return;
    }
    const std::string glob = name_glob(typed);
    if (glob.empty()) {
        palette_.set_results({}, core::tr("* any text, ? one character, [abc] one of them"));
        return;
    }
    const std::vector<std::size_t> rows = folder->matching(glob);
    const std::size_t shown = folder->entries().size();
    if (rows.empty()) {
        palette_.set_results({}, core::trf("None of {} match", shown));
        return;
    }
    std::vector<PaletteItem> items;
    const auto row = [&](std::string id, std::string label, bool add) {
        items.push_back({.id = std::move(id),
                         .label = std::move(label),
                         .keys = {},
                         .remember = false,
                         .action = [this, glob, add] { select_pattern(glob, add); },
                         .path = false,
                         .quick_look = {},
                         .open = {}});
    };
    const std::size_t count = rows.size();
    row("pattern:select", core::trnf("Select {} Item", "Select {} Items", count, count), false);
    // Adding differs from selecting only when something else is selected.
    const auto selected_in = std::ranges::count_if(
        rows, [&](std::size_t i) { return folder->is_selected(folder->entries()[i].name); });
    if (folder->selected_count() > static_cast<std::size_t>(selected_in)) {
        row("pattern:add", core::trf("Add {} to the Selection", count), true);
    }
    palette_.set_results(std::move(items), core::trf("{} of {} match", count, shown));
}

void Browser::select_pattern(const std::string& glob, bool add) {
    if (const std::shared_ptr<Folder> folder = current_folder()) {
        // Matched again: the folder may have changed since the last key.
        const std::vector<std::size_t> rows = folder->matching(glob);
        if (rows.empty()) {
            show_message(core::tr("Nothing matches any more"), false);
            return;
        }
        folder->select_rows(rows, add);
    }
}

void Browser::refresh_found() {
    if (!finder_ || !palette_.external()) {
        return;
    }
    const std::filesystem::path& root = finder_->root();
    std::vector<PaletteItem> items;
    items.reserve(finder_->results().size());
    for (const FoundFile& found : finder_->results()) {
        const auto then = [this, root, path = found.path](FoundAction after) {
            return [this, root, path, after] { show_found(root, path, after); };
        };
        items.push_back({.id = "file:" + found.path,
                         .label = found.path,
                         .keys = found.directory ? core::tr("Folder") : "",
                         .remember = false,
                         .action = then(FoundAction::show),
                         .path = true,
                         .quick_look = then(FoundAction::quick_look),
                         .open = then(FoundAction::open)});
    }
    palette_.set_results(std::move(items), finder_->status(), finder_->replacing());
}

void Browser::show_found(const std::filesystem::path& root, const std::string& relative,
                         FoundAction after) {
    const std::filesystem::path target = root / relative;
    const std::filesystem::path parent = target.parent_path();
    quick_look_.close();
    if (pane().mode == Mode::columns) {
        // From the columns' first folder when the file is inside it: the way there stays.
        std::filesystem::path from = root;
        if (pane().columns.column_count() > 0) {
            const std::filesystem::path first = pane().columns.column(0).folder().path();
            const auto [in_first, in_target] = std::ranges::mismatch(first, target);
            if (in_first == first.end()) {
                from = first;
            }
        }
        pane().columns.reveal(from, target);
        redraw_();
    } else {
        open(parent);
        if (const std::shared_ptr<Folder> shown = current_folder()) {
            shown->select_name(target.filename().string());
        }
    }
    note_location();
    found_after_.reset();
    if (after != FoundAction::show) {
        found_after_ =
            FoundAfter{.folder = parent, .name = target.filename().string(), .action = after};
    }
}

void Browser::settle_found(Clock::time_point now) {
    if (!found_after_) {
        return;
    }
    const std::shared_ptr<Folder> folder = current_folder();
    if (!folder || folder->path() != found_after_->folder || folder->cursor_pending()) {
        return;  // still on its way
    }
    const FoundAfter after = *found_after_;
    found_after_.reset();
    const fs::Entry* const cursor = folder->cursor_entry();
    if (cursor == nullptr || cursor->name != after.name) {
        return;  // gone meanwhile
    }
    if (after.action == FoundAction::quick_look) {
        quick_look_.open(folder, now);
    } else if (!open_selection() && cursor->is_directory()) {
        ui::KeyEvent enter;  // a folder: into it
        enter.keysym = XKB_KEY_Return;
        view_key(enter, now);
    }
    redraw_();
}

}  // namespace nordend::views
