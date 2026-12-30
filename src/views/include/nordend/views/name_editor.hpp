#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "nordend/fs/entry.hpp"
#include "nordend/theme/palette.hpp"
#include "nordend/ui/geometry.hpp"
#include "nordend/ui/renderer.hpp"
#include "nordend/ui/seat.hpp"
#include "nordend/ui/text_field.hpp"
#include "nordend/views/edit_slot.hpp"
#include "nordend/views/folder.hpp"

namespace nordend::views {

// Renaming in place (F2, and a new folder's name): a text field over the entry's name, with the
// name selected but for its extension. With several entries the field holds the first one's name
// without its extension, all selected, and the name confirmed goes to all of them, each keeping its
// own extension; Enter on it unchanged gives it to the others, the first keeping its name. Enter
// confirms, Escape cancels, a click elsewhere confirms (an unchanged name only closes).
// A confirmed name that cannot be a name is refused at once and the field stays; a good one is
// handed to rename and the field waits, keys swallowed, until finished() says how it went: on
// success it closes, on failure it stays for another try.
//
// Loop thread only.
class NameEditor {
public:
    // from may be a path; to is a name alone.
    using Rename =
        std::function<void(std::shared_ptr<Folder> folder, std::string from, std::string to)>;
    // keep: the entry whose name it is, unchanged, which keeps it (empty: none).
    using RenameSeveral =
        std::function<void(std::shared_ptr<Folder> folder, std::vector<std::string> names,
                           std::string name, std::string keep)>;

    // problem shows why a name was refused.
    NameEditor(std::function<void()> redraw, Rename rename, RenameSeveral rename_several,
               std::function<void(std::string problem)> problem);

    // Edits the last part of name, folder's entry; a directory's whole name is selected.
    void start(std::shared_ptr<Folder> folder, std::string name, bool directory);

    // Edits one name for folder's entries called names, the field over the first one, a
    // directory.
    void start(std::shared_ptr<Folder> folder, std::vector<std::string> names, bool directory);

    [[nodiscard]] bool active() const noexcept { return folder_ != nullptr; }

    // True when the user has changed the text in the open field.
    [[nodiscard]] bool modified() const noexcept { return active() && field_.text() != original_; }

    // A rename is on its way.
    [[nodiscard]] bool busy() const noexcept { return busy_; }

    // The field opened last: a rename's outcome goes to the field it came from.
    [[nodiscard]] std::uint64_t session() const noexcept { return session_; }

    [[nodiscard]] const std::shared_ptr<Folder>& folder() const noexcept { return folder_; }

    [[nodiscard]] const ui::TextField& field() const noexcept { return field_; }

    // While active every key is the editor's: true.
    bool key(const ui::KeyEvent& event);

    // A press inside the field moves the caret (true), and the drag that follows is the field's
    // until the button is up; elsewhere it confirms and returns false, so the press goes on to
    // what is under it.
    bool pointer(const ui::PointerEvent& event);

    // The button came up elsewhere: the field's drag ends.
    void end_field_drag() noexcept { field_.end_drag(); }

    // Text pasted into the field (its first line, control characters left out).
    void paste(std::string_view text);

    // The selected text, taken out of the field; empty, and nothing done, while a rename is on its
    // way. Copying reads field().selected_text(), which changes nothing and so works then too.
    std::string cut();

    // enter: by Enter, which gives an unchanged name to the other entries too.
    void confirm(bool enter = false);
    void cancel();

    // The outcome of the rename confirmed in session; another field's is ignored.
    void finished(std::uint64_t session, bool renamed);

    [[nodiscard]] EditSlot& slot() noexcept { return slot_; }

    // The field over the slot's rect, when the view placed it this frame.
    void draw(ui::Renderer& renderer, const theme::Palette& palette);

private:
    // The entry named last is no longer held past the chooser's filter.
    void release();
    void close(bool release_hold = true);

    std::function<void()> redraw_;
    Rename rename_;
    RenameSeveral rename_several_;
    std::function<void(std::string)> problem_;
    std::shared_ptr<Folder> folder_;
    std::string held_;  // listed past a file chooser's filter while its name is edited
    std::vector<std::string> names_;  // the entries renamed, when several
    std::string original_;            // the field's text at the start
    ui::TextField field_;
    EditSlot slot_;
    std::uint64_t session_{0};
    bool busy_{false};
};

}  // namespace nordend::views
