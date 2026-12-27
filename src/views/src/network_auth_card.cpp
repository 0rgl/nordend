#include "nordend/views/network_auth_card.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <xkbcommon/xkbcommon-keysyms.h>

#include "draw_helpers.hpp"
#include "nordend/core/i18n.hpp"
#include "nordend/core/utf8.hpp"
#include "nordend/ui/text_field.hpp"

namespace nordend::views {
namespace {

constexpr float kPasswordCardWidth = 480.0F;
constexpr float kQuestionCardWidth = 560.0F;
constexpr float kMargin = 24.0F;
constexpr float kPadding = 24.0F;
constexpr float kTitleSize = 16.0F;
constexpr float kTextSize = 13.0F;
constexpr float kSmallSize = 12.0F;
constexpr float kTitleRow = 30.0F;
constexpr float kLabelRow = 20.0F;
constexpr float kFieldHeight = 34.0F;
constexpr float kFieldGap = 12.0F;
constexpr float kFieldPad = 12.0F;
constexpr float kCheckRow = 28.0F;
constexpr float kCheckSize = 15.0F;
constexpr float kProblemRow = 34.0F;
constexpr float kButtonHeight = 34.0F;
constexpr float kButtonGap = 8.0F;
constexpr float kButtonPad = 28.0F;
constexpr float kMinButtonWidth = 104.0F;
constexpr float kLineHeight = 19.0F;
constexpr float kTextBoxPad = 12.0F;
constexpr float kMinQuestionBox = 96.0F;
constexpr std::size_t kMaxPromptMessageBytes = 512;
constexpr std::size_t kMaxPromptMessageLines = 6;

// Control characters, and those that change the direction of text: they could disguise a
// fingerprint.
bool is_forbidden_control(char32_t cp) noexcept {
    return (cp < 0x20U) || (cp >= 0x7FU && cp <= 0x9FU) || cp == 0x200EU || cp == 0x200FU ||
           (cp >= 0x202AU && cp <= 0x202EU) || (cp >= 0x2066U && cp <= 0x2069U);
}

std::string sanitize_text(std::string_view text, bool multiline) {
    if (!multiline) {
        text = text.substr(0, text.find_first_of("\r\n"));
    }
    std::string out;
    out.reserve(text.size());
    for (std::size_t at = 0; at < text.size();) {
        const std::size_t start = at;
        const char32_t cp = core::next_utf8_codepoint(text, at);
        if (multiline && cp == '\n') {
            out.push_back('\n');
        } else if (multiline && cp == '\t') {
            out.append("    ");
        } else if (cp <= 0x10FFFFU && !is_forbidden_control(cp)) {
            out.append(text.substr(start, at - start));
        }
    }
    return out;
}

std::string sanitize_prompt_message(std::string_view text) {
    std::string out;
    out.reserve(std::min(text.size(), kMaxPromptMessageBytes));
    bool truncated = false;
    bool prev_cr = false;
    for (std::size_t at = 0; at < text.size();) {
        const std::size_t start = at;
        const char32_t cp = core::next_utf8_codepoint(text, at);
        if (cp == '\r') {
            prev_cr = true;
            if (out.size() + 1 > kMaxPromptMessageBytes) {
                truncated = true;
                break;
            }
            out.push_back('\n');
            continue;
        }
        if (cp == '\n') {
            const bool skip = prev_cr;
            prev_cr = false;
            if (skip) {
                continue;
            }
            if (out.size() + 1 > kMaxPromptMessageBytes) {
                truncated = true;
                break;
            }
            out.push_back('\n');
            continue;
        }
        prev_cr = false;
        if (cp == '\t') {
            if (out.size() + 1 > kMaxPromptMessageBytes) {
                truncated = true;
                break;
            }
            out.push_back(' ');
            continue;
        }
        if (cp <= 0x10FFFFU && !is_forbidden_control(cp)) {
            const std::size_t len = at - start;
            if (out.size() + len > kMaxPromptMessageBytes) {
                truncated = true;
                break;
            }
            out.append(text.substr(start, len));
        }
    }
    const auto is_trim = [](char ch) { return ch == ' ' || ch == '\n'; };
    while (!out.empty() && is_trim(out.front())) {
        out.erase(out.begin());
    }
    while (!out.empty() && is_trim(out.back())) {
        out.pop_back();
    }
    if (truncated && !out.empty()) {
        out.append("…");
    }
    return out;
}

void push_long_token(ui::Renderer& renderer, std::string_view token, float limit, float font_size,
                     std::vector<std::string>& lines) {
    std::size_t start = 0;
    while (start < token.size()) {
        std::size_t end = start;
        (void)core::next_utf8_codepoint(token, end);
        while (end < token.size()) {
            std::size_t next = end;
            (void)core::next_utf8_codepoint(token, next);
            if (text_width(renderer, token.substr(start, next - start), font_size) > limit) {
                break;
            }
            end = next;
        }
        lines.emplace_back(token.substr(start, end - start));
        start = end;
    }
}

std::vector<std::string> wrap_plain_text(ui::Renderer& renderer, std::string_view text,
                                         float max_width, float font_size) {
    std::vector<std::string> lines;
    const float limit = std::max(40.0F, max_width);
    std::size_t pos = 0;
    while (pos <= text.size()) {
        const std::size_t nl = text.find('\n', pos);
        const std::string_view para =
            nl == std::string_view::npos ? text.substr(pos) : text.substr(pos, nl - pos);
        if (para.empty()) {
            lines.emplace_back();
        } else {
            std::string current;
            std::size_t at = 0;
            while (at < para.size()) {
                const std::size_t sp = para.find(' ', at);
                const std::string_view word =
                    sp == std::string_view::npos ? para.substr(at) : para.substr(at, sp - at);
                const std::string candidate =
                    current.empty() ? std::string{word} : (current + ' ' + std::string{word});
                if (!word.empty() && text_width(renderer, candidate, font_size) <= limit) {
                    current = candidate;
                } else {
                    if (!current.empty()) {
                        lines.push_back(std::move(current));
                        current.clear();
                    }
                    if (!word.empty()) {
                        if (text_width(renderer, word, font_size) <= limit) {
                            current.assign(word);
                        } else {
                            push_long_token(renderer, word, limit, font_size, lines);
                        }
                    }
                }
                if (sp == std::string_view::npos) {
                    break;
                }
                at = sp + 1;
            }
            if (!current.empty()) {
                lines.push_back(std::move(current));
            }
        }
        if (nl == std::string_view::npos) {
            break;
        }
        pos = nl + 1;
    }
    if (lines.empty()) {
        lines.emplace_back();
    }
    return lines;
}

ui::Rect draw_card_frame(ui::Renderer& renderer, const ui::Rect& bounds, float width, float height,
                         const theme::Palette& palette) {
    const ui::Rect card{bounds.x + ((bounds.width - width) / 2.0F),
                        bounds.y + ((bounds.height - height) / 2.0F), width, height};
    renderer.draw_box(card, {.fill = palette.surface_container_high,
                             .radius = ui::Corners::all(14.0F),
                             .border_width = 1.0F,
                             .border = palette.outline_variant});
    return card;
}

void draw_button(ui::Renderer& renderer, const ui::Rect& rect, std::string_view label,
                 ui::Color fill, ui::Color text) {
    renderer.draw_box(rect, {.fill = fill, .radius = ui::Corners::all(8.0F)});
    renderer.draw_text(label, rect.x + 14.0F, rect.y + ((kButtonHeight - kTextSize) / 2.0F) - 2.0F,
                       kTextSize, text, std::max(1.0F, rect.width - 20.0F));
}

}  // namespace

NetworkAuthCard::NetworkAuthCard(Handlers handlers) : handlers_{std::move(handlers)} {}

void NetworkAuthCard::reset_state() {
    ++prompt_;
    secret_.clear();
    username_.set_text({});
    domain_.set_text({});
    username_.end_drag();
    domain_.end_drag();
    message_.clear();
    warning_.clear();
    problem_.clear();
    question_text_.clear();
    choices_.clear();
    unencrypted_ = false;
    guest_ = false;
    remember_ = false;
    busy_ = false;
    scroll_bar_.reset();
    hovered_ = {};
    clear_layout();
}

void NetworkAuthCard::open_password(const PasswordRequest& request) {
    const bool keep_fields = request.retry && mode_ == Mode::password;
    const std::string prev_user = keep_fields ? username_.text() : std::string{};
    const std::string prev_domain = keep_fields ? domain_.text() : std::string{};
    const bool prev_remember = keep_fields && remember_;

    reset_state();
    mode_ = Mode::password;
    title_ = core::trf("Connect to “{}”", sanitize_text(request.server, false));
    message_ = sanitize_prompt_message(request.message);
    unencrypted_ = request.unencrypted;
    warning_ =
        unencrypted_
            ? std::string{core::tr(
                  "This connection is not encrypted. Your password will be sent in plain text.")}
            : std::string{};
    problem_ = request.retry ? std::string{core::tr("Authentication failed")} : std::string{};

    need_username_ = request.need_username;
    need_domain_ = request.need_domain;
    need_password_ = request.need_password;
    allow_guest_ = request.allow_guest;
    allow_remember_ = request.allow_remember;
    remember_ = allow_remember_ && prev_remember;

    username_.set_text(keep_fields && !prev_user.empty() ? prev_user
                                                         : sanitize_text(request.username, false));
    domain_.set_text(keep_fields && !prev_domain.empty() ? prev_domain
                                                         : sanitize_text(request.domain, false));
    focus_ = initial_focus();
    redraw();
}

void NetworkAuthCard::open_question(const QuestionRequest& request) {
    reset_state();
    mode_ = Mode::question;
    title_ = core::trf("Connect to “{}”", sanitize_text(request.server, false));
    question_text_ = sanitize_text(request.message, true);
    choices_.reserve(request.choices.size());
    for (const std::string& choice : request.choices) {
        choices_.push_back(sanitize_text(choice, false));
    }
    scroller_.jump_to(0.0F);
    redraw();
}

void NetworkAuthCard::close() {
    reset_state();
    if (std::exchange(mode_, Mode::none) != Mode::none) {
        redraw();
    }
}

void NetworkAuthCard::choose(std::size_t index) {
    if (mode_ != Mode::question || busy_ || index >= choices_.size()) {
        return;
    }
    close();
    if (handlers_.submit_choice) {
        handlers_.submit_choice(index);
    }
}

std::vector<NetworkAuthCard::Focus> NetworkAuthCard::focus_order() const {
    std::vector<Focus> order;
    if (!guest_) {
        if (need_username_) {
            order.push_back(Focus::username);
        }
        if (need_domain_) {
            order.push_back(Focus::domain);
        }
        if (need_password_) {
            order.push_back(Focus::password);
        }
    }
    if (allow_guest_) {
        order.push_back(Focus::guest);
    }
    if (allow_remember_ && !guest_) {
        order.push_back(Focus::remember);
    }
    return order;
}

NetworkAuthCard::Focus NetworkAuthCard::initial_focus() const {
    if (need_username_ && username_.text().empty()) {
        return Focus::username;
    }
    if (need_domain_ && domain_.text().empty()) {
        return Focus::domain;
    }
    if (need_password_) {
        return Focus::password;
    }
    const std::vector<Focus> order = focus_order();
    return order.empty() ? Focus::password : order.front();
}

void NetworkAuthCard::step_focus(int delta) {
    const std::vector<Focus> order = focus_order();
    if (order.empty()) {
        return;
    }
    const auto it = std::ranges::find(order, focus_);
    std::size_t next = 0;
    if (it != order.end()) {
        const auto current = static_cast<std::size_t>(it - order.begin());
        next =
            delta < 0 ? (current + order.size() - 1) % order.size() : (current + 1) % order.size();
    }
    focus_ = order[next];
    redraw();
}

void NetworkAuthCard::toggle_guest() {
    if (!allow_guest_ || busy_) {
        return;
    }
    guest_ = !guest_;
    if (guest_) {
        secret_.clear();
        focus_ = Focus::guest;
    }
    problem_.clear();
    redraw();
}

void NetworkAuthCard::toggle_remember() {
    if (!allow_remember_ || guest_ || busy_) {
        return;
    }
    remember_ = !remember_;
    redraw();
}

std::string NetworkAuthCard::selected_text() const {
    const ui::TextField* const field = active_text_field(*this);
    return field != nullptr ? field->selected_text() : std::string{};
}

std::string NetworkAuthCard::cut() {
    ui::TextField* const field = active_text_field(*this);
    if (field == nullptr) {
        return {};
    }
    std::string text = field->cut();
    if (!text.empty()) {
        problem_.clear();
        redraw();
    }
    return text;
}

void NetworkAuthCard::paste(std::string_view text) {
    if (!accepts_text()) {
        return;
    }
    std::string clean = sanitize_text(text, false);
    if (clean.empty()) {
        return;
    }
    if (ui::TextField* const field = active_text_field(*this); field != nullptr) {
        field->insert(clean);
    } else {
        secret_.append(clean);
    }
    ::explicit_bzero(clean.data(), clean.size());
    problem_.clear();
    redraw();
}

void NetworkAuthCard::type_password(const ui::KeyEvent& event) {
    if (event.modifiers.alt || event.modifiers.super) {
        return;
    }
    if (event.keysym == XKB_KEY_BackSpace) {
        if (event.modifiers.ctrl) {
            secret_.clear();
        } else {
            secret_.erase_last_character();
        }
    } else if (!event.modifiers.ctrl && ui::typable(event.text)) {
        secret_.append(event.text);
    } else {
        return;
    }
    problem_.clear();
    redraw();
}

void NetworkAuthCard::submit_password() {
    if (mode_ != Mode::password || busy_) {
        return;
    }
    busy_ = true;
    problem_.clear();
    redraw();
    PasswordReply reply;
    if (guest_) {
        reply.anonymous = true;
        reply.save = PasswordSave::never;
    } else {
        reply.username = need_username_ ? username_.text() : std::string{};
        reply.domain = need_domain_ ? domain_.text() : std::string{};
        reply.password = need_password_ ? secret_.view() : std::string_view{};
        reply.save = allow_remember_ && remember_ ? PasswordSave::permanently : PasswordSave::never;
    }
    if (handlers_.submit_password) {
        handlers_.submit_password(reply);
    }
    secret_.clear();
}

void NetworkAuthCard::cancel() {
    close();
    if (handlers_.cancel) {
        handlers_.cancel();
    }
}

bool NetworkAuthCard::key(const ui::KeyEvent& event, Clock::time_point now) {
    if (!is_open()) {
        return false;
    }
    if (event.keysym == XKB_KEY_Escape) {
        cancel();
        return true;
    }
    const bool plain = !event.modifiers.ctrl && !event.modifiers.alt && !event.modifiers.super;
    if (mode_ == Mode::question) {
        if (!plain) {
            return true;
        }
        const float page = std::max(kLineHeight, question_area_.height - 24.0F);
        switch (event.keysym) {
            case XKB_KEY_Return:
            case XKB_KEY_KP_Enter:
                if (!event.repeat) {
                    cancel();  // Default is Cancel: Enter never accepts.
                }
                return true;
            case XKB_KEY_Up:
                scroller_.glide_to(scroller_.destination() - (3.0F * kLineHeight), now);
                break;
            case XKB_KEY_Down:
                scroller_.glide_to(scroller_.destination() + (3.0F * kLineHeight), now);
                break;
            case XKB_KEY_Page_Up:
                scroller_.glide_to(scroller_.destination() - page, now);
                break;
            case XKB_KEY_Page_Down:
                scroller_.glide_to(scroller_.destination() + page, now);
                break;
            case XKB_KEY_Home:
                scroller_.jump_to(0.0F);
                break;
            case XKB_KEY_End:
                scroller_.jump_to(scroller_.max_offset());
                break;
            default:
                return true;
        }
        redraw();
        return true;
    }

    if (busy_) {
        return true;
    }
    if (plain && (event.keysym == XKB_KEY_Tab || event.keysym == XKB_KEY_ISO_Left_Tab)) {
        const bool back = event.keysym == XKB_KEY_ISO_Left_Tab || event.modifiers.shift;
        step_focus(back ? -1 : 1);
        return true;
    }
    if (plain && (event.keysym == XKB_KEY_Return || event.keysym == XKB_KEY_KP_Enter)) {
        if (!event.repeat) {
            submit_password();
        }
        return true;
    }
    if (plain && event.keysym == XKB_KEY_space) {
        if (focus_ == Focus::guest) {
            toggle_guest();
            return true;
        }
        if (focus_ == Focus::remember) {
            toggle_remember();
            return true;
        }
    }
    if (password_focused()) {
        type_password(event);
    } else if (ui::TextField* const field = active_text_field(*this);
               field != nullptr && field->key(event)) {
        problem_.clear();
        redraw();
    }
    return true;
}

NetworkAuthCard::Hit NetworkAuthCard::hit_at(float x, float y) const {
    if (cancel_button_.contains(x, y)) {
        return {.kind = HitKind::cancel};
    }
    if (busy_) {
        return {};
    }
    if (mode_ == Mode::password) {
        if (connect_button_.contains(x, y)) {
            return {.kind = HitKind::connect};
        }
        if (allow_guest_ && guest_rect_.contains(x, y)) {
            return {.kind = HitKind::guest};
        }
        if (allow_remember_ && !guest_ && remember_rect_.contains(x, y)) {
            return {.kind = HitKind::remember};
        }
    } else if (mode_ == Mode::question) {
        for (std::size_t i = 0; i < choice_buttons_.size(); ++i) {
            if (choice_buttons_[i].contains(x, y)) {
                return {.kind = HitKind::choice, .index = i};
            }
        }
    }
    return {};
}

bool NetworkAuthCard::clickable_at(float x, float y) const {
    return hit_at(x, y).kind != HitKind::none;
}

bool NetworkAuthCard::text_cursor_at(float x, float y) const {
    if (!can_edit_password_fields()) {
        return false;
    }
    return (need_username_ && username_rect_.contains(x, y)) ||
           (need_domain_ && domain_rect_.contains(x, y)) ||
           (need_password_ && password_rect_.contains(x, y));
}

void NetworkAuthCard::pointer(const ui::PointerEvent& event, Clock::time_point now) {
    if (!is_open()) {
        return;
    }
    using Kind = ui::PointerEvent::Kind;

    if (mode_ == Mode::question) {
        if (event.kind == Kind::scroll) {
            if (event.wheel_y != 0.0F) {
                scroller_.wheel(event.wheel_y, now);
            } else if (event.scroll_y != 0.0F) {
                scroller_.finger(event.scroll_y, now);
            }
            if (event.scroll_finger && event.scroll_stop) {
                scroller_.release(now);
            }
            redraw();
            return;
        }
        if ((event.kind == Kind::press && event.button == ui::PointerButton::left &&
             scroll_bar_.press(event.x, event.y, scroller_, now)) ||
            (event.kind == Kind::motion && scroll_bar_.drag(event.x, event.y, scroller_))) {
            redraw();
            return;
        }
        if (event.kind == Kind::release && event.button == ui::PointerButton::left &&
            scroll_bar_.release()) {
            scroll_bar_.set_hovered(scroll_bar_.claims(event.x, event.y));
            redraw();
            return;
        }
        if (event.kind == Kind::motion || event.kind == Kind::enter || event.kind == Kind::leave) {
            const bool over_bar = event.kind != Kind::leave && scroll_bar_.claims(event.x, event.y);
            if (scroll_bar_.set_hovered(over_bar)) {
                redraw();
            }
        }
    } else if (username_.drag(event) || domain_.drag(event)) {
        redraw();
        return;
    }

    const Hit over = event.kind == Kind::leave ? Hit{} : hit_at(event.x, event.y);
    if (over != hovered_) {
        hovered_ = over;
        redraw();
    }
    if (event.kind != Kind::press || event.button != ui::PointerButton::left) {
        return;
    }

    if (can_edit_password_fields()) {
        if (need_username_ && username_rect_.contains(event.x, event.y)) {
            focus_ = Focus::username;
            username_.press(event);
            redraw();
            return;
        }
        if (need_domain_ && domain_rect_.contains(event.x, event.y)) {
            focus_ = Focus::domain;
            domain_.press(event);
            redraw();
            return;
        }
        if (need_password_ && password_rect_.contains(event.x, event.y)) {
            focus_ = Focus::password;
            redraw();
            return;
        }
    }

    switch (over.kind) {
        case HitKind::cancel:
            cancel();
            break;
        case HitKind::connect:
            submit_password();
            break;
        case HitKind::choice:
            choose(over.index);
            break;
        case HitKind::guest:
            focus_ = Focus::guest;
            toggle_guest();
            break;
        case HitKind::remember:
            focus_ = Focus::remember;
            toggle_remember();
            break;
        case HitKind::none:
            break;
    }
}

void NetworkAuthCard::clear_layout() {
    username_rect_ = {};
    domain_rect_ = {};
    password_rect_ = {};
    guest_rect_ = {};
    remember_rect_ = {};
    question_area_ = {};
    cancel_button_ = {};
    connect_button_ = {};
    choice_buttons_.clear();
}

void NetworkAuthCard::draw(ui::Renderer& renderer, const ui::Rect& bounds,
                           const theme::Palette& palette, Clock::time_point now) {
    if (!is_open()) {
        return;
    }
    renderer.fill_rect(bounds, palette.scrim.with_alpha(0.55F));
    if (mode_ == Mode::password) {
        draw_password(renderer, bounds, palette);
    } else if (mode_ == Mode::question) {
        draw_question(renderer, bounds, palette, now);
    }
}

void NetworkAuthCard::draw_password(ui::Renderer& renderer, const ui::Rect& bounds,
                                    const theme::Palette& palette) {
    clear_layout();
    const float width =
        std::min(kPasswordCardWidth, std::max(1.0F, bounds.width - (2.0F * kMargin)));
    const float room = std::max(0.0F, width - (2.0F * kPadding));

    std::vector<std::string> message_lines;
    if (!message_.empty()) {
        message_lines = wrap_plain_text(renderer, message_, room - 16.0F, kTextSize);
        if (message_lines.size() > kMaxPromptMessageLines) {
            message_lines.resize(kMaxPromptMessageLines);
            message_lines.back().append("…");
        }
    }
    const float message_h =
        message_lines.empty()
            ? 0.0F
            : (static_cast<float>(message_lines.size()) * kLineHeight) + 16.0F + kFieldGap;

    std::vector<std::string> warning_lines;
    if (!warning_.empty()) {
        warning_lines = wrap_plain_text(renderer, warning_, room - 16.0F, kSmallSize);
    }
    const float warning_h =
        warning_lines.empty()
            ? 0.0F
            : (static_cast<float>(warning_lines.size()) * 17.0F) + 16.0F + kFieldGap;

    const int fields = static_cast<int>(need_username_) + static_cast<int>(need_domain_) +
                       static_cast<int>(need_password_);
    const int checks = static_cast<int>(allow_guest_) + static_cast<int>(allow_remember_);
    const float height = kPadding + kTitleRow + message_h + warning_h +
                         (static_cast<float>(fields) * (kLabelRow + kFieldHeight + kFieldGap)) +
                         (static_cast<float>(checks) * kCheckRow) + kProblemRow + kButtonHeight +
                         kPadding;

    const ui::Rect card = draw_card_frame(renderer, bounds, width, height, palette);
    renderer.push_clip(card);

    const float left = card.x + kPadding;
    float y = card.y + kPadding;
    renderer.draw_text(title_, left, y, kTitleSize, palette.on_surface, room, ui::Ellipsis::middle);
    y += kTitleRow;

    if (!message_lines.empty()) {
        const float box_h = (static_cast<float>(message_lines.size()) * kLineHeight) + 16.0F;
        renderer.draw_box({left, y, room, box_h}, {.fill = palette.surface_container_highest,
                                                   .radius = ui::Corners::all(8.0F),
                                                   .border_width = 1.0F,
                                                   .border = palette.outline_variant});
        float my = y + 8.0F;
        for (const std::string& line : message_lines) {
            renderer.draw_text(line, left + 8.0F, my, kTextSize, palette.on_surface,
                               std::max(1.0F, room - 16.0F), ui::Ellipsis::end);
            my += kLineHeight;
        }
        y += box_h + kFieldGap;
    }

    if (!warning_lines.empty()) {
        const float box_h = (static_cast<float>(warning_lines.size()) * 17.0F) + 16.0F;
        renderer.draw_box({left, y, room, box_h}, {.fill = palette.error_container,
                                                   .radius = ui::Corners::all(8.0F),
                                                   .border_width = 1.0F,
                                                   .border = palette.error.with_alpha(0.5F)});
        float wy = y + 8.0F;
        for (const std::string& line : warning_lines) {
            renderer.draw_text(line, left + 8.0F, wy, kSmallSize, palette.on_error_container,
                               std::max(1.0F, room - 16.0F));
            wy += 17.0F;
        }
        y += box_h + kFieldGap;
    }

    const bool fields_active = can_edit_password_fields();
    const auto draw_text_input = [&](std::string_view label, ui::TextField& field, Focus which,
                                     ui::Rect& rect) {
        renderer.draw_text(label, left, y, kSmallSize,
                           fields_active ? palette.on_surface_variant : palette.outline, room);
        y += kLabelRow;
        rect = {left, y, room, kFieldHeight};
        const bool is_focused = fields_active && focus_ == which;
        field.draw(renderer, rect, kTextSize,
                   {.background = palette.surface_container_highest,
                    .border = is_focused ? palette.primary : palette.outline_variant,
                    .text = fields_active ? palette.on_surface : palette.outline,
                    .selection = palette.secondary_container,
                    .caret = is_focused ? palette.primary : palette.surface_container_highest});
        y += kFieldHeight + kFieldGap;
    };

    if (need_username_) {
        draw_text_input(core::tr("Username"), username_, Focus::username, username_rect_);
    }
    if (need_domain_) {
        draw_text_input(core::tr("Domain"), domain_, Focus::domain, domain_rect_);
    }
    if (need_password_) {
        renderer.draw_text(core::tr("Password"), left, y, kSmallSize,
                           fields_active ? palette.on_surface_variant : palette.outline, room);
        y += kLabelRow;
        password_rect_ = {left, y, room, kFieldHeight};
        const bool is_focused = fields_active && focus_ == Focus::password;
        renderer.draw_box(password_rect_,
                          {.fill = palette.surface_container_highest,
                           .radius = ui::Corners::all(8.0F),
                           .border_width = is_focused ? 1.5F : 1.0F,
                           .border = is_focused ? palette.primary : palette.outline_variant});
        std::string dots;
        for (std::size_t i = secret_.characters(); i > 0; --i) {
            dots += "•";
        }
        const ui::Rect inside{password_rect_.x + kFieldPad, password_rect_.y,
                              std::max(1.0F, room - (2.0F * kFieldPad)), password_rect_.height};
        const float dots_width = dots.empty() ? 0.0F : text_width(renderer, dots, kTextSize);
        const float dots_x = std::min(inside.x, inside.right() - 2.0F - dots_width);
        renderer.push_clip(inside);
        if (!dots.empty()) {
            renderer.draw_text(dots, dots_x, y + ((kFieldHeight - kTextSize) / 2.0F) - 2.0F,
                               kTextSize, fields_active ? palette.on_surface : palette.outline);
        }
        if (is_focused) {
            renderer.fill_rect({dots_x + dots_width, y + 8.0F, 1.5F, kFieldHeight - 16.0F},
                               palette.primary);
        }
        renderer.pop_clip();
        y += kFieldHeight + kFieldGap;
    }

    const auto draw_checkbox = [&](std::string_view label, bool checked, bool enabled, Focus which,
                                   HitKind kind, ui::Rect& rect) {
        rect = {left, y, room, kCheckRow};
        const bool is_focused = enabled && focus_ == which;
        if (is_focused || (enabled && hovered_.kind == kind)) {
            renderer.draw_box(rect, {.fill = palette.surface_container_highest,
                                     .radius = ui::Corners::all(6.0F),
                                     .border_width = is_focused ? 1.0F : 0.0F,
                                     .border = palette.primary});
        }
        const ui::Rect box{left + 4.0F, y + ((kCheckRow - kCheckSize) / 2.0F), kCheckSize,
                           kCheckSize};
        renderer.draw_box(
            box, {.fill = checked && enabled ? palette.primary : palette.surface_container_highest,
                  .radius = ui::Corners::all(3.0F),
                  .border_width = checked && enabled ? 0.0F : 1.0F,
                  .border = enabled ? palette.outline : palette.outline_variant});
        if (checked && enabled) {
            const float check_size = kCheckSize - 2.0F;
            const float check_w = text_width(renderer, "✓", check_size);
            renderer.draw_text("✓", box.x + ((box.width - check_w) / 2.0F), box.y - 1.0F,
                               check_size, palette.on_primary);
        }
        const float text_x = box.right() + 8.0F;
        renderer.draw_text(label, text_x, y + ((kCheckRow - kTextSize) / 2.0F) - 1.0F, kTextSize,
                           enabled ? palette.on_surface : palette.outline,
                           std::max(1.0F, rect.right() - text_x - 4.0F));
        y += kCheckRow;
    };

    if (allow_guest_) {
        draw_checkbox(core::tr("Connect as guest"), guest_, !busy_, Focus::guest, HitKind::guest,
                      guest_rect_);
    }
    if (allow_remember_) {
        draw_checkbox(core::tr("Remember password"), remember_, !busy_ && !guest_, Focus::remember,
                      HitKind::remember, remember_rect_);
    }

    if (busy_) {
        renderer.draw_text(core::tr("Connecting…"), left, y + 7.0F, kTextSize,
                           palette.on_surface_variant, room);
    } else if (!problem_.empty()) {
        renderer.draw_text(problem_, left, y + 7.0F, kTextSize, palette.error, room);
    }
    y += kProblemRow;

    // TRANSLATORS: a button; the key after the spaces presses it, keep it
    const std::string cancel_label{core::tr("Cancel   Esc")};
    // TRANSLATORS: a button; the key after the spaces presses it, keep it
    const std::string connect_label{core::tr("Connect   ↵")};
    const float half = std::max(0.0F, (room - kButtonGap) / 2.0F);
    const auto btn_w = [&](const std::string& label) {
        return std::min(
            half, std::max(kMinButtonWidth, text_width(renderer, label, kTextSize) + kButtonPad));
    };
    const float connect_w = btn_w(connect_label);
    const float cancel_w = btn_w(cancel_label);
    connect_button_ = {card.right() - kPadding - connect_w, y, connect_w, kButtonHeight};
    cancel_button_ = {connect_button_.x - kButtonGap - cancel_w, y, cancel_w, kButtonHeight};

    draw_button(renderer, cancel_button_, cancel_label,
                hovered_.kind == HitKind::cancel ? palette.surface_bright
                                                 : palette.surface_container_highest,
                palette.on_surface);
    draw_button(
        renderer, connect_button_, connect_label,
        busy_ ? palette.surface_container_highest
              : (hovered_.kind == HitKind::connect ? palette.primary_container : palette.primary),
        busy_ ? palette.outline
              : (hovered_.kind == HitKind::connect ? palette.on_primary_container
                                                   : palette.on_primary));
    renderer.pop_clip();
}

void NetworkAuthCard::draw_question(ui::Renderer& renderer, const ui::Rect& bounds,
                                    const theme::Palette& palette, Clock::time_point now) {
    clear_layout();
    const float width =
        std::min(kQuestionCardWidth, std::max(1.0F, bounds.width - (2.0F * kMargin)));
    const float room = std::max(0.0F, width - (2.0F * kPadding));

    struct ButtonLayout {
        bool is_cancel{false};
        std::size_t choice_index{0};
        std::string label;
        float width{0.0F};
        std::size_t row{0};
    };

    const std::string cancel_label{core::tr("Cancel   Esc")};
    std::vector<ButtonLayout> buttons;
    buttons.reserve(choices_.size() + 1);
    const auto add_btn = [&](bool is_cancel, std::size_t index, std::string label) {
        const float w = std::min(
            room, std::max(kMinButtonWidth, text_width(renderer, label, kTextSize) + kButtonPad));
        buttons.push_back(
            {.is_cancel = is_cancel, .choice_index = index, .label = std::move(label), .width = w});
    };
    for (std::size_t i = 0; i < choices_.size(); ++i) {
        add_btn(false, i, choices_[i]);
    }
    add_btn(true, 0, cancel_label);

    std::size_t row_count = 1;
    float row_used = 0.0F;
    for (ButtonLayout& btn : buttons) {
        const float needed = row_used == 0.0F ? btn.width : kButtonGap + btn.width;
        if (row_used > 0.0F && row_used + needed > room) {
            ++row_count;
            row_used = btn.width;
        } else {
            row_used += needed;
        }
        btn.row = row_count - 1;
    }
    const float buttons_height = (static_cast<float>(row_count) * kButtonHeight) +
                                 (static_cast<float>(row_count - 1) * kButtonGap);

    const float text_inner_width = std::max(40.0F, room - (2.0F * kTextBoxPad) - 12.0F);
    const std::vector<std::string> lines =
        wrap_plain_text(renderer, question_text_, text_inner_width, kTextSize);
    const float content_h = (static_cast<float>(lines.size()) * kLineHeight) + (2.0F * kTextBoxPad);
    const float chrome_h = kPadding + kTitleRow + 16.0F + buttons_height + kPadding;
    const float max_card_h = std::max(chrome_h + kMinQuestionBox, bounds.height - (2.0F * kMargin));
    const float box_h = std::min(content_h, std::max(kMinQuestionBox, max_card_h - chrome_h));

    const ui::Rect card = draw_card_frame(renderer, bounds, width, chrome_h + box_h, palette);
    renderer.push_clip(card);

    const float left = card.x + kPadding;
    float y = card.y + kPadding;
    renderer.draw_text(title_, left, y, kTitleSize, palette.on_surface, room, ui::Ellipsis::middle);
    y += kTitleRow;

    question_area_ = {left, y, room, box_h};
    renderer.draw_box(question_area_, {.fill = palette.surface_container_highest,
                                       .radius = ui::Corners::all(8.0F),
                                       .border_width = 1.0F,
                                       .border = palette.outline_variant});
    scroller_.set_extent(content_h, box_h);
    scroller_.advance(now);
    const float offset = scroller_.offset();

    renderer.push_clip(question_area_);
    float ty = question_area_.y + kTextBoxPad - offset;
    for (const std::string& line : lines) {
        if (ty + kLineHeight >= question_area_.y && ty <= question_area_.bottom()) {
            renderer.draw_text(line, question_area_.x + kTextBoxPad, ty, kTextSize,
                               palette.on_surface, text_inner_width);
        }
        ty += kLineHeight;
    }
    renderer.pop_clip();
    scroll_bar_.place(question_area_, scroller_, now);
    scroll_bar_.draw(renderer, palette);
    y += box_h + 16.0F;

    choice_buttons_.assign(choices_.size(), ui::Rect{});
    for (std::size_t r = 0; r < row_count; ++r) {
        float total_w = 0.0F;
        std::size_t in_row = 0;
        for (const ButtonLayout& btn : buttons) {
            if (btn.row == r) {
                total_w += (in_row++ > 0 ? kButtonGap : 0.0F) + btn.width;
            }
        }
        float bx = card.right() - kPadding - total_w;
        const float by = y + (static_cast<float>(r) * (kButtonHeight + kButtonGap));
        for (const ButtonLayout& btn : buttons) {
            if (btn.row != r) {
                continue;
            }
            const ui::Rect rect{bx, by, btn.width, kButtonHeight};
            if (btn.is_cancel) {
                cancel_button_ = rect;
                const bool hovered = hovered_.kind == HitKind::cancel;
                draw_button(renderer, rect, btn.label,
                            hovered ? palette.primary_container : palette.primary,
                            hovered ? palette.on_primary_container : palette.on_primary);
            } else {
                choice_buttons_[btn.choice_index] = rect;
                const bool hovered =
                    hovered_.kind == HitKind::choice && hovered_.index == btn.choice_index;
                draw_button(renderer, rect, btn.label,
                            hovered ? palette.surface_bright : palette.surface_container_highest,
                            palette.on_surface);
            }
            bx += btn.width + kButtonGap;
        }
    }
    renderer.pop_clip();
}

}  // namespace nordend::views
