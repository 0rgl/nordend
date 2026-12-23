#include "nordend/views/name_editor.hpp"

#include <utility>
#include <xkbcommon/xkbcommon-keysyms.h>

#include "nordend/fs/operations.hpp"

namespace nordend::views {

NameEditor::NameEditor(std::function<void()> redraw, Rename rename, RenameSeveral rename_several,
                       std::function<void(std::string problem)> problem)
    : redraw_{std::move(redraw)},
      rename_{std::move(rename)},
      rename_several_{std::move(rename_several)},
      problem_{std::move(problem)} {}

void NameEditor::start(std::shared_ptr<Folder> folder, std::string name, bool directory) {
    release();
    folder_ = std::move(folder);
    held_ = name;
    folder_->hold_name(name);
    names_.clear();
    busy_ = false;
    ++session_;
    slot_ = EditSlot{.folder = folder_.get(), .name = name, .rect = std::nullopt};
    name.erase(0, name.rfind('/') + 1);
    // The name without its extension, as the part one usually changes; a folder's whole name.
    const std::size_t end = directory ? name.size() : fs::extension_start(name);
    original_ = name;
    field_.set_text(std::move(name));
    field_.select(0, end);
    redraw_();
}

void NameEditor::start(std::shared_ptr<Folder> folder, std::vector<std::string> names,
                       bool directory) {
    if (names.size() < 2) {
        if (!names.empty()) {
            start(std::move(folder), std::move(names.front()), directory);
        }
        return;
    }
    release();
    folder_ = std::move(folder);
    busy_ = false;
    ++session_;
    slot_ = EditSlot{.folder = folder_.get(), .name = names.front(), .rect = std::nullopt};
    const std::string first = names.front().substr(names.front().rfind('/') + 1);
    original_ = directory ? first : first.substr(0, fs::extension_start(first));
    names_ = std::move(names);
    field_.set_text(original_);
    field_.select(0, field_.text().size());
    redraw_();
}

bool NameEditor::key(const ui::KeyEvent& event) {
    if (!active()) {
        return false;
    }
    if (busy_) {
        return true;
    }
    const bool plain = !event.modifiers.ctrl && !event.modifiers.alt;
    if (plain && (event.keysym == XKB_KEY_Return || event.keysym == XKB_KEY_KP_Enter)) {
        confirm(true);
    } else if (plain && event.keysym == XKB_KEY_Escape) {
        cancel();
    } else if (field_.key(event)) {
        redraw_();
    }
    return true;
}

bool NameEditor::pointer(const ui::PointerEvent& event) {
    if (!active()) {
        return false;
    }
    if (field_.drag(event)) {
        redraw_();
        return true;
    }
    if (event.kind != ui::PointerEvent::Kind::press) {
        return false;
    }
    const ui::Rect& box = field_.bounds();
    const bool inside = slot_.rect && event.x >= box.x && event.x < box.right() &&
                        event.y >= box.y && event.y < box.bottom();
    if (inside && event.button == ui::PointerButton::left) {
        if (!busy_) {
            field_.press(event);
            redraw_();
        }
        return true;
    }
    if (!busy_) {
        confirm();
    }
    return false;
}

void NameEditor::paste(std::string_view text) {
    if (!active() || busy_) {
        return;
    }
    std::string line;
    for (const char c : text.substr(0, text.find_first_of("\r\n"))) {
        if (static_cast<unsigned char>(c) >= 0x20U && c != 0x7F) {
            line.push_back(c);
        }
    }
    field_.insert(line);
    redraw_();
}

std::string NameEditor::cut() {
    if (!active() || busy_) {
        return {};
    }
    std::string text = field_.cut();
    if (!text.empty()) {
        redraw_();
    }
    return text;
}

void NameEditor::confirm(bool enter) {
    if (!active() || busy_) {
        return;
    }
    const std::string& name = field_.text();
    const bool unchanged = name == original_;
    if (unchanged && (names_.empty() || !enter)) {
        close();
        return;
    }
    if (const std::optional<std::string> problem = fs::name_problem(name)) {
        problem_(*problem);
        return;
    }
    busy_ = true;
    if (names_.empty()) {
        rename_(folder_, slot_.name, name);
    } else {
        rename_several_(folder_, names_, name, unchanged ? names_.front() : std::string{});
    }
}

void NameEditor::cancel() {
    if (active() && !busy_) {
        close();
    }
}

void NameEditor::finished(std::uint64_t session, bool renamed) {
    if (session != session_ || !busy_) {
        return;
    }
    busy_ = false;
    if (renamed) {
        close(false);  // the old name leaves the listing, and its hold with it
    } else {
        redraw_();
    }
}

void NameEditor::release() {
    if (folder_) {
        folder_->release_name(held_);
    }
    held_.clear();
}

void NameEditor::close(bool release_hold) {
    if (release_hold) {
        release();
    } else {
        held_.clear();
    }
    folder_.reset();
    names_.clear();
    slot_ = EditSlot{};
    busy_ = false;
    redraw_();
}

void NameEditor::draw(ui::Renderer& renderer, const theme::Palette& palette) {
    if (!active() || !slot_.rect) {
        return;
    }
    field_.draw(renderer, *slot_.rect, slot_.text_size,
                {.background = palette.surface_container_highest,
                 .border = busy_ ? palette.outline : palette.primary,
                 .text = palette.on_surface,
                 .selection = palette.secondary_container,
                 .caret = busy_ ? palette.surface_container_highest : palette.on_surface});
}

}  // namespace nordend::views
