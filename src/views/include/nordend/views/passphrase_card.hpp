#pragma once

#include <array>
#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

#include "nordend/core/secret.hpp"
#include "nordend/theme/palette.hpp"
#include "nordend/ui/geometry.hpp"
#include "nordend/ui/renderer.hpp"
#include "nordend/ui/seat.hpp"

namespace nordend::views {

// Asks for the passphrase of an encrypted disk, taking every key and click while open. The field
// has no copy, cut, paste or undo: each would leave the passphrase in other memory.
class PassphraseCard {
public:
    struct Handlers {
        std::function<void()> redraw;
        // The passphrase is only valid during the call.
        std::function<void(std::string_view passphrase)> submit;
        // Escape or Cancel; the card is closed by then.
        std::function<void()> cancel;
    };

    explicit PassphraseCard(Handlers handlers);

    void open(const std::string& name);

    // Closes without calling cancel.
    void close();

    // Shows problem and lets another passphrase be typed.
    void fail(std::string problem);

    // Shows problem and takes no more typing: only Escape or Cancel closes the card.
    void give_up(std::string problem);

    [[nodiscard]] bool is_open() const noexcept { return open_; }

    [[nodiscard]] bool is_busy() const noexcept { return busy_; }

    [[nodiscard]] bool gave_up() const noexcept { return given_up_; }

    [[nodiscard]] const std::string& title() const noexcept { return title_; }

    [[nodiscard]] const std::string& problem() const noexcept { return problem_; }

    // How many characters are typed.
    [[nodiscard]] std::size_t typed() const { return secret_.characters(); }

    [[nodiscard]] ui::Rect cancel_button() const noexcept { return buttons_.at(kCancel); }

    [[nodiscard]] ui::Rect unlock_button() const noexcept { return buttons_.at(kUnlock); }

    // Every key while open: true.
    bool key(const ui::KeyEvent& event);

    void pointer(const ui::PointerEvent& event);

    void draw(ui::Renderer& renderer, const ui::Rect& bounds, const theme::Palette& palette);

    [[nodiscard]] bool clickable_at(float x, float y) const { return button_at(x, y).has_value(); }

private:
    static constexpr std::size_t kCancel = 0;
    static constexpr std::size_t kUnlock = 1;
    static constexpr std::size_t kButtons = 2;

    [[nodiscard]] bool can_submit() const noexcept { return can_type() && !secret_.empty(); }

    [[nodiscard]] bool can_type() const noexcept { return !busy_ && !given_up_; }

    [[nodiscard]] std::optional<std::size_t> button_at(float x, float y) const;
    void type(const ui::KeyEvent& event);
    void submit();
    void cancel();

    Handlers handlers_;
    core::Secret secret_;
    std::string title_;
    std::string problem_;
    bool open_{false};
    bool busy_{false};
    bool given_up_{false};
    std::array<ui::Rect, kButtons> buttons_{};  // as last drawn
    std::optional<std::size_t> hovered_;
};

}  // namespace nordend::views
