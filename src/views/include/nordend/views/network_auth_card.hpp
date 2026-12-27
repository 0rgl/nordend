#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include "nordend/core/secret.hpp"
#include "nordend/theme/palette.hpp"
#include "nordend/ui/geometry.hpp"
#include "nordend/ui/renderer.hpp"
#include "nordend/ui/scroller.hpp"
#include "nordend/ui/seat.hpp"
#include "nordend/ui/text_field.hpp"
#include "nordend/views/scroll_bar.hpp"

namespace nordend::views {

// Asks for a network share's username, domain and password, or whether to trust its certificate or
// SSH key, which Enter never accepts. The password can be pasted, but not copied or cut.
//
// Loop thread only.
class NetworkAuthCard {
public:
    using Clock = ui::Scroller::Clock;

    enum class Mode : std::uint8_t { none, password, question };

    enum class Focus : std::uint8_t { username, domain, password, guest, remember };

    enum class PasswordSave : std::uint8_t { never, permanently };

    struct PasswordRequest {
        // Bookmark server name for the title (never gvfs prompt text).
        std::string server{};    // NOLINT(readability-redundant-member-init)
        std::string message{};   // NOLINT(readability-redundant-member-init)
        std::string username{};  // NOLINT(readability-redundant-member-init)
        std::string domain{};    // NOLINT(readability-redundant-member-init)
        bool need_username{false};
        bool need_domain{false};
        bool need_password{true};
        bool allow_guest{false};
        bool allow_remember{false};
        bool unencrypted{false};  // True for ftp and dav
        bool retry{false};        // True when gvfs repeats the same prompt
    };

    // Password is borrowed from core::Secret and valid only during submit_password().
    struct PasswordReply {
        bool anonymous{false};
        std::string username{};  // NOLINT(readability-redundant-member-init)
        std::string domain{};    // NOLINT(readability-redundant-member-init)
        std::string_view password{};
        PasswordSave save{PasswordSave::never};
    };

    struct QuestionRequest {
        // Bookmark server name for the title (never gvfs prompt text).
        std::string server{};                // NOLINT(readability-redundant-member-init)
        std::string message{};               // NOLINT(readability-redundant-member-init)
        std::vector<std::string> choices{};  // NOLINT(readability-redundant-member-init)
    };

    struct Handlers {
        std::function<void()> redraw;
        std::function<void(const PasswordReply& reply)> submit_password;
        std::function<void(std::size_t choice)> submit_choice;
        // Escape, Cancel button, or Enter on a question prompt; the card is closed by then.
        std::function<void()> cancel;
    };

    explicit NetworkAuthCard(Handlers handlers);

    void open_password(const PasswordRequest& request);
    void open_question(const QuestionRequest& request);

    // Closes without calling cancel, wiping any typed password and fields.
    void close();

    // Selects a choice on an open question prompt (as clicking its button).
    void choose(std::size_t index);

    [[nodiscard]] bool is_open() const noexcept { return mode_ != Mode::none; }

    [[nodiscard]] Mode mode() const noexcept { return mode_; }

    [[nodiscard]] bool is_busy() const noexcept { return busy_; }

    [[nodiscard]] Focus focus() const noexcept { return focus_; }

    [[nodiscard]] const std::string& title() const noexcept { return title_; }

    [[nodiscard]] const std::string& message() const noexcept { return message_; }

    [[nodiscard]] const std::string& warning() const noexcept { return warning_; }

    [[nodiscard]] const std::string& problem() const noexcept { return problem_; }

    [[nodiscard]] bool unencrypted() const noexcept { return unencrypted_; }

    [[nodiscard]] bool guest() const noexcept { return guest_; }

    [[nodiscard]] bool remember() const noexcept { return remember_; }

    [[nodiscard]] const std::string& username() const noexcept { return username_.text(); }

    [[nodiscard]] const std::string& domain() const noexcept { return domain_.text(); }

    [[nodiscard]] std::size_t typed() const { return secret_.characters(); }

    [[nodiscard]] const std::string& question_text() const noexcept { return question_text_; }

    [[nodiscard]] const std::vector<std::string>& choices() const noexcept { return choices_; }

    [[nodiscard]] bool animating() const noexcept { return scroller_.animating(); }

    // Where a paste goes. It changes with the field and with every prompt, so that a clipboard
    // read finishing late can be dropped.
    struct Input {
        std::uint64_t prompt{0};
        Focus focus{Focus::password};

        bool operator==(const Input&) const = default;
    };

    [[nodiscard]] Input input() const noexcept { return {.prompt = prompt_, .focus = focus_}; }

    // The username, the domain or the password has the keyboard.
    [[nodiscard]] bool accepts_text() const noexcept {
        return password_focused() || active_text_field(*this) != nullptr;
    }

    // Copying and cutting never take the password.
    [[nodiscard]] std::string selected_text() const;
    std::string cut();
    void paste(std::string_view text);

    bool key(const ui::KeyEvent& event, Clock::time_point now = Clock::now());
    void pointer(const ui::PointerEvent& event, Clock::time_point now = Clock::now());
    void draw(ui::Renderer& renderer, const ui::Rect& bounds, const theme::Palette& palette,
              Clock::time_point now = Clock::now());

    [[nodiscard]] bool clickable_at(float x, float y) const;
    [[nodiscard]] bool text_cursor_at(float x, float y) const;

    [[nodiscard]] ui::Rect cancel_button() const noexcept { return cancel_button_; }

    [[nodiscard]] ui::Rect connect_button() const noexcept { return connect_button_; }

    [[nodiscard]] ui::Rect choice_button(std::size_t index) const noexcept {
        return index < choice_buttons_.size() ? choice_buttons_[index] : ui::Rect{};
    }

private:
    enum class HitKind : std::uint8_t { none, cancel, connect, choice, guest, remember };

    struct Hit {
        HitKind kind{HitKind::none};
        std::size_t index{0};

        bool operator==(const Hit&) const = default;
    };

    template <class Self>
    static std::conditional_t<std::is_const_v<Self>, const ui::TextField*, ui::TextField*>
    active_text_field(Self& self) noexcept {
        if (!self.can_edit_password_fields()) {
            return nullptr;
        }
        if (self.focus_ == Focus::username && self.need_username_) {
            return &self.username_;
        }
        if (self.focus_ == Focus::domain && self.need_domain_) {
            return &self.domain_;
        }
        return nullptr;
    }

    [[nodiscard]] bool can_edit_password_fields() const noexcept {
        return mode_ == Mode::password && !busy_ && !guest_;
    }

    [[nodiscard]] bool password_focused() const noexcept {
        return can_edit_password_fields() && need_password_ && focus_ == Focus::password;
    }

    void redraw() const {
        if (handlers_.redraw) {
            handlers_.redraw();
        }
    }

    [[nodiscard]] std::vector<Focus> focus_order() const;
    [[nodiscard]] Focus initial_focus() const;
    void step_focus(int delta);
    void toggle_guest();
    void toggle_remember();
    void type_password(const ui::KeyEvent& event);
    void submit_password();
    void cancel();
    [[nodiscard]] Hit hit_at(float x, float y) const;
    void reset_state();
    void clear_layout();
    void draw_password(ui::Renderer& renderer, const ui::Rect& bounds,
                       const theme::Palette& palette);
    void draw_question(ui::Renderer& renderer, const ui::Rect& bounds,
                       const theme::Palette& palette, Clock::time_point now);

    Handlers handlers_;
    Mode mode_{Mode::none};
    std::uint64_t prompt_{0};
    bool busy_{false};
    std::string title_;
    std::string message_;
    std::string warning_;
    std::string problem_;

    ui::TextField username_;
    ui::TextField domain_;
    core::Secret secret_;
    bool need_username_{false};
    bool need_domain_{false};
    bool need_password_{true};
    bool allow_guest_{false};
    bool allow_remember_{false};
    bool unencrypted_{false};
    bool guest_{false};
    bool remember_{false};
    Focus focus_{Focus::password};

    std::string question_text_;
    std::vector<std::string> choices_;
    ui::Scroller scroller_;
    ScrollBar scroll_bar_;

    ui::Rect username_rect_{};
    ui::Rect domain_rect_{};
    ui::Rect password_rect_{};
    ui::Rect guest_rect_{};
    ui::Rect remember_rect_{};
    ui::Rect question_area_{};
    ui::Rect cancel_button_{};
    ui::Rect connect_button_{};
    std::vector<ui::Rect> choice_buttons_;
    Hit hovered_{};
};

}  // namespace nordend::views
