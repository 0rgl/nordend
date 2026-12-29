#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <optional>
#include <string>

#include "nordend/core/i18n.hpp"
#include "nordend/theme/palette.hpp"
#include "nordend/ui/geometry.hpp"
#include "nordend/ui/renderer.hpp"
#include "nordend/ui/seat.hpp"

namespace nordend::views {

// The question before something that cannot be undone (deleting for good, replacing a file
// when saving, stopping transfers to quit), on a card over the window. By default Enter confirms
// and Escape cancels; with Default::cancel (also applied to any question promoted from the queue
// after a previous one closes) both Enter and Escape cancel so only clicking the action button
// confirms. While it is open it takes every key and click.
//
// Loop thread only.
class ConfirmDialog {
public:
    enum class Default : std::uint8_t { action, cancel };

    using Id = std::uint64_t;

    // confirmed: the action button (or Enter when Default::action); false: Escape, Cancel (or
    // Enter when Default::cancel).
    using Answer = std::function<void(bool confirmed)>;

    explicit ConfirmDialog(std::function<void()> redraw);

    // Queues a question behind any open one and returns its id. title: "Delete “P1.ORF”
    // permanently?"; detail: the line under it ("Adding up the size…", changed later by
    // set_detail); action: the button that does it ("Delete"); note: the dimmed line under the
    // detail.
    Id open(std::string title, std::string detail, std::string action, Answer answer,
            std::string note = core::tr("Nothing goes to the trash: this cannot be undone."),
            Default default_button = Default::action);

    void set_title(std::string title);
    void set_detail(std::string detail);
    void set_detail(Id id, std::string detail);

    // Closes every open and queued question, answering false to each.
    void close();

    // Closes only the question with id (shown or queued), answering false to it.
    void close(Id id);

    // Confirms as a click on the action button (tests).
    void confirm();

    [[nodiscard]] bool is_open() const noexcept { return !queue_.empty(); }

    // The question shown.
    [[nodiscard]] std::optional<Id> shown() const {
        return queue_.empty() ? std::nullopt : std::optional{queue_.front().id};
    }

    [[nodiscard]] std::size_t pending_count() const noexcept { return queue_.size(); }

    [[nodiscard]] const std::string& title() const noexcept;

    [[nodiscard]] const std::string& detail() const noexcept;

    [[nodiscard]] const std::string& action() const noexcept;

    [[nodiscard]] Default default_button() const noexcept {
        return queue_.empty() ? Default::action : queue_.front().default_button;
    }

    // The action button's drawn label, with the Enter hint only when Enter confirms.
    [[nodiscard]] std::string action_label() const;

    [[nodiscard]] const std::string& note() const noexcept;

    [[nodiscard]] ui::Rect cancel_button() const noexcept { return buttons_.at(kCancel); }

    [[nodiscard]] ui::Rect action_button() const noexcept { return buttons_.at(kAction); }

    // Every key while open: true.
    bool key(const ui::KeyEvent& event);

    void pointer(const ui::PointerEvent& event);

    void draw(ui::Renderer& renderer, const ui::Rect& bounds, const theme::Palette& palette);

    // One of its buttons is there, as last drawn.
    [[nodiscard]] bool clickable_at(float x, float y) const {
        return std::ranges::any_of(
            buttons_, [x, y](const ui::Rect& button) { return button.contains(x, y); });
    }

private:
    // The buttons, left to right.
    static constexpr std::size_t kCancel = 0;
    static constexpr std::size_t kAction = 1;
    static constexpr std::size_t kButtons = 2;

    struct Question {
        Id id{0};
        std::string title;
        std::string detail;
        std::string action;
        std::string note;
        Default default_button{Default::action};
        Answer answer;
    };

    void choose(bool confirmed);

    std::function<void()> redraw_;
    std::deque<Question> queue_;
    Id next_id_{0};
    std::array<ui::Rect, kButtons> buttons_{};  // as last drawn
    std::optional<std::size_t> hovered_;
};

}  // namespace nordend::views
