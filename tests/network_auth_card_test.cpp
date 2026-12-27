#include "nordend/views/network_auth_card.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <string>
#include <string_view>
#include <vector>
#include <xkbcommon/xkbcommon-keysyms.h>

#include <doctest/doctest.h>

#include "nordend/ui/seat.hpp"

using nordend::ui::KeyEvent;
using nordend::ui::Modifiers;
using nordend::views::NetworkAuthCard;

namespace {

KeyEvent key_event(xkb_keysym_t keysym, std::string text = {}, Modifiers modifiers = {}) {
    KeyEvent event;
    event.keysym = keysym;
    event.text = std::move(text);
    event.modifiers = modifiers;
    return event;
}

struct RecordedPassword {
    bool anonymous{false};
    std::string username;
    std::string domain;
    std::string password;
    NetworkAuthCard::PasswordSave save{NetworkAuthCard::PasswordSave::never};
};

struct CardHarness {
    std::vector<RecordedPassword> passwords;
    std::vector<std::size_t> choices;
    int cancelled{0};
    int redraws{0};

    NetworkAuthCard card{
        {.redraw = [this] { ++redraws; },
         .submit_password =
             [this](const NetworkAuthCard::PasswordReply& reply) {
                 passwords.push_back({.anonymous = reply.anonymous,
                                      .username = reply.username,
                                      .domain = reply.domain,
                                      .password = std::string{reply.password},
                                      .save = reply.save});
             },
         .submit_choice = [this](std::size_t choice) { choices.push_back(choice); },
         .cancel = [this] { ++cancelled; }}};

    void type(std::string_view text) {
        for (const char ch : text) {
            card.key(key_event(XKB_KEY_a, std::string{ch}));
        }
    }
};

}  // namespace

TEST_CASE("network auth card: focus starts in first empty field, Tab and Shift+Tab cycle fields") {
    CardHarness h;
    CHECK_FALSE(h.card.is_open());
    CHECK_FALSE(h.card.key(key_event(XKB_KEY_Return)));

    // Empty username, domain, password -> starts on username.
    h.card.open_password({.server = "nas.local",
                          .need_username = true,
                          .need_domain = true,
                          .need_password = true,
                          .allow_guest = true,
                          .allow_remember = true});
    CHECK(h.card.is_open());
    CHECK(h.card.mode() == NetworkAuthCard::Mode::password);
    CHECK(h.card.title() == "Connect to “nas.local”");
    CHECK(h.card.focus() == NetworkAuthCard::Focus::username);
    CHECK_FALSE(h.card.remember());
    CHECK_FALSE(h.card.guest());

    h.card.key(key_event(XKB_KEY_Tab));
    CHECK(h.card.focus() == NetworkAuthCard::Focus::domain);
    h.card.key(key_event(XKB_KEY_Tab));
    CHECK(h.card.focus() == NetworkAuthCard::Focus::password);
    h.card.key(key_event(XKB_KEY_Tab));
    CHECK(h.card.focus() == NetworkAuthCard::Focus::guest);
    h.card.key(key_event(XKB_KEY_Tab));
    CHECK(h.card.focus() == NetworkAuthCard::Focus::remember);
    h.card.key(key_event(XKB_KEY_Tab));
    CHECK(h.card.focus() == NetworkAuthCard::Focus::username);

    h.card.key(key_event(XKB_KEY_ISO_Left_Tab));
    CHECK(h.card.focus() == NetworkAuthCard::Focus::remember);
    h.card.key(key_event(XKB_KEY_Tab, {}, {.shift = true}));
    CHECK(h.card.focus() == NetworkAuthCard::Focus::guest);

    // Pre-filled username -> starts on domain.
    h.card.open_password({.server = "nas.local",
                          .username = "alice",
                          .need_username = true,
                          .need_domain = true,
                          .need_password = true});
    CHECK(h.card.focus() == NetworkAuthCard::Focus::domain);

    // Pre-filled username and domain -> starts on password.
    h.card.open_password({.server = "nas.local",
                          .username = "alice",
                          .domain = "WORKGROUP",
                          .need_username = true,
                          .need_domain = true,
                          .need_password = true});
    CHECK(h.card.focus() == NetworkAuthCard::Focus::password);
}

TEST_CASE("network auth card: wrong password then right keeps user and domain, wipes password") {
    CardHarness h;
    h.card.open_password({.server = "nas.local",
                          .username = "default_u",
                          .domain = "WORKGROUP",
                          .need_username = true,
                          .need_domain = true,
                          .need_password = true,
                          .allow_guest = true,
                          .allow_remember = true});
    // Edit username and domain before submitting wrong password.
    h.card.key(key_event(XKB_KEY_Tab));  // guest
    h.card.key(key_event(XKB_KEY_Tab));  // remember
    h.card.key(key_event(XKB_KEY_Tab));  // username
    REQUIRE(h.card.focus() == NetworkAuthCard::Focus::username);
    h.card.key(key_event(XKB_KEY_a, {}, {.ctrl = true}));
    h.type("bob");
    h.card.key(key_event(XKB_KEY_Tab));  // domain
    h.card.key(key_event(XKB_KEY_a, {}, {.ctrl = true}));
    h.type("CORP");
    h.card.key(key_event(XKB_KEY_Tab));  // password
    h.type("wrong");
    CHECK(h.card.typed() == 5);
    h.card.key(key_event(XKB_KEY_Return));

    REQUIRE(h.passwords.size() == 1);
    CHECK_FALSE(h.passwords[0].anonymous);
    CHECK(h.passwords[0].username == "bob");
    CHECK(h.passwords[0].domain == "CORP");
    CHECK(h.passwords[0].password == "wrong");
    CHECK(h.passwords[0].save == NetworkAuthCard::PasswordSave::never);
    CHECK(h.card.is_busy());
    CHECK(h.card.typed() == 0);

    // Second AskPassword in the same mount: gvfs sends default values again.
    h.card.open_password({.server = "nas.local",
                          .username = "default_u",
                          .domain = "WORKGROUP",
                          .need_username = true,
                          .need_domain = true,
                          .need_password = true,
                          .allow_guest = true,
                          .allow_remember = true,
                          .retry = true});
    CHECK(h.card.is_open());
    CHECK_FALSE(h.card.is_busy());
    CHECK(h.card.username() == "bob");
    CHECK(h.card.domain() == "CORP");
    CHECK(h.card.typed() == 0);
    CHECK(h.card.focus() == NetworkAuthCard::Focus::password);
    CHECK_FALSE(h.card.problem().empty());

    // Toggle "Remember password" and submit the right password.
    h.type("right");
    CHECK(h.card.problem().empty());
    h.card.key(key_event(XKB_KEY_Tab));  // guest
    h.card.key(key_event(XKB_KEY_Tab));  // remember
    REQUIRE(h.card.focus() == NetworkAuthCard::Focus::remember);
    h.card.key(key_event(XKB_KEY_space, " "));
    CHECK(h.card.remember());
    h.card.key(key_event(XKB_KEY_Return));

    REQUIRE(h.passwords.size() == 2);
    CHECK(h.passwords[1].username == "bob");
    CHECK(h.passwords[1].domain == "CORP");
    CHECK(h.passwords[1].password == "right");
    CHECK(h.passwords[1].save == NetworkAuthCard::PasswordSave::permanently);
    CHECK(h.card.typed() == 0);
}

TEST_CASE("network auth card: guest mode clears password and submits anonymous") {
    CardHarness h;
    h.card.open_password({.server = "nas.local",
                          .username = "alice",
                          .need_username = true,
                          .need_password = true,
                          .allow_guest = true,
                          .allow_remember = true});
    h.type("secret");
    CHECK(h.card.typed() == 6);
    h.card.key(key_event(XKB_KEY_Tab));  // guest
    REQUIRE(h.card.focus() == NetworkAuthCard::Focus::guest);
    h.card.key(key_event(XKB_KEY_space, " "));
    CHECK(h.card.guest());
    CHECK(h.card.typed() == 0);

    // Tab stays on guest while guest mode hides/disables credential fields.
    h.card.key(key_event(XKB_KEY_Tab));
    CHECK(h.card.focus() == NetworkAuthCard::Focus::guest);

    h.card.key(key_event(XKB_KEY_Return));
    REQUIRE(h.passwords.size() == 1);
    CHECK(h.passwords[0].anonymous);
    CHECK(h.passwords[0].username.empty());
    CHECK(h.passwords[0].domain.empty());
    CHECK(h.passwords[0].password.empty());
    CHECK(h.passwords[0].save == NetworkAuthCard::PasswordSave::never);
}

TEST_CASE("network auth card: unencrypted warning for ftp and dav") {
    CardHarness h;
    h.card.open_password({.server = "ftp.example.com", .need_password = true, .unencrypted = true});
    CHECK(h.card.unencrypted());
    CHECK_FALSE(h.card.warning().empty());
    // Typing does not dismiss the security warning.
    h.type("a");
    CHECK_FALSE(h.card.warning().empty());

    h.card.open_password(
        {.server = "sftp.example.com", .need_password = true, .unencrypted = false});
    CHECK_FALSE(h.card.unencrypted());
    CHECK(h.card.warning().empty());
}

TEST_CASE(
    "network auth card: password can be pasted but not copied, and does not survive closing") {
    CardHarness h;
    h.card.open_password({.server = "nas.local", .need_username = true, .need_password = true});
    // Paste/copy works on username.
    REQUIRE(h.card.focus() == NetworkAuthCard::Focus::username);
    h.card.paste("alice\nignored");
    CHECK(h.card.username() == "alice");
    h.card.key(key_event(XKB_KEY_a, {}, {.ctrl = true}));
    CHECK(h.card.selected_text() == "alice");

    // On password: no copy, cut, select-all or undo; Ctrl+V is the browser's, which calls paste().
    h.card.key(key_event(XKB_KEY_Tab));
    REQUIRE(h.card.focus() == NetworkAuthCard::Focus::password);
    h.type("abc");
    CHECK(h.card.typed() == 3);
    for (const xkb_keysym_t keysym :
         std::to_array<xkb_keysym_t>({XKB_KEY_v, XKB_KEY_c, XKB_KEY_x, XKB_KEY_z, XKB_KEY_a})) {
        CHECK(h.card.key(key_event(keysym, {}, {.ctrl = true})));
        CHECK(h.card.typed() == 3);
    }
    h.card.paste("p\x01 w\u202E\nignored");
    CHECK(h.card.typed() == 6);
    h.card.paste("\n");
    h.card.paste(std::string(600, 'x'));  // more than core::Secret takes
    CHECK(h.card.typed() == 6);
    CHECK(h.card.selected_text().empty());
    CHECK(h.card.cut().empty());
    CHECK(h.card.typed() == 6);

    // Ctrl+Backspace clears password; close wipes it too.
    h.card.key(key_event(XKB_KEY_BackSpace, {}, {.ctrl = true}));
    CHECK(h.card.typed() == 0);
    h.type("secret");
    CHECK(h.card.typed() == 6);
    h.card.close();
    CHECK_FALSE(h.card.is_open());
    CHECK(h.card.typed() == 0);
    CHECK(h.card.username().empty());
    CHECK(h.card.domain().empty());
    CHECK(h.cancelled == 0);

    // Repeated Enter never submits.
    h.card.open_password({.server = "nas.local", .need_password = true});
    CHECK(h.card.typed() == 0);
    h.type("x");
    KeyEvent held = key_event(XKB_KEY_Return);
    held.repeat = true;
    CHECK(h.card.key(held));
    CHECK(h.passwords.empty());

    // Escape cancels and wipes password.
    CHECK(h.card.key(key_event(XKB_KEY_Escape)));
    CHECK_FALSE(h.card.is_open());
    CHECK(h.card.typed() == 0);
    CHECK(h.cancelled == 1);
}

TEST_CASE("network auth card: certificate and SSH host key prompt never accepts on Enter") {
    CardHarness h;
    const std::string gvfs_text =
        "The identity of the remote computer (evil.example) cannot be verified.\n"
        "SHA256 fingerprint: ab:cd:ef:12:34\n"
        "Are you sure you want to continue?";
    h.card.open_question({.server = "my-nas.local",
                          .message = gvfs_text,
                          .choices = {"Log In Anyway", "Cancel Log In"}});

    CHECK(h.card.is_open());
    CHECK(h.card.mode() == NetworkAuthCard::Mode::question);
    // Title comes from our bookmark server, never from gvfs text.
    CHECK(h.card.title() == "Connect to “my-nas.local”");
    CHECK(h.card.title().find("evil.example") == std::string::npos);
    CHECK(h.card.question_text() == gvfs_text);
    CHECK(h.card.choices() == std::vector<std::string>{"Log In Anyway", "Cancel Log In"});

    // Enter cancels, never accepts a choice.
    CHECK(h.card.key(key_event(XKB_KEY_Return)));
    CHECK_FALSE(h.card.is_open());
    CHECK(h.choices.empty());
    CHECK(h.cancelled == 1);

    // KP_Enter also cancels, never accepts.
    h.card.open_question(
        {.server = "my-nas.local", .message = gvfs_text, .choices = {"Yes", "No"}});
    CHECK(h.card.key(key_event(XKB_KEY_KP_Enter)));
    CHECK_FALSE(h.card.is_open());
    CHECK(h.choices.empty());
    CHECK(h.cancelled == 2);

    // Explicit choice (e.g. clicking a choice button) submits that index.
    h.card.open_question({.server = "my-nas.local",
                          .message = gvfs_text,
                          .choices = {"Log In Anyway", "Cancel Log In"}});
    // Navigation keys scroll the prompt without closing or accepting.
    CHECK(h.card.key(key_event(XKB_KEY_Down)));
    CHECK(h.card.key(key_event(XKB_KEY_Page_Down)));
    CHECK(h.card.key(key_event(XKB_KEY_Home)));
    CHECK(h.card.key(key_event(XKB_KEY_End)));
    CHECK(h.card.is_open());
    CHECK(h.choices.empty());

    h.card.choose(0);
    CHECK_FALSE(h.card.is_open());
    CHECK(h.choices == std::vector<std::size_t>{0});
    CHECK(h.cancelled == 2);
}

TEST_CASE("network auth card: optional flags omit guest and remember from Tab cycle") {
    CardHarness h;
    h.card.open_password({.server = "sftp.local",
                          .need_username = true,
                          .need_domain = false,
                          .need_password = true,
                          .allow_guest = false,
                          .allow_remember = false});
    CHECK(h.card.focus() == NetworkAuthCard::Focus::username);
    h.card.key(key_event(XKB_KEY_Tab));
    CHECK(h.card.focus() == NetworkAuthCard::Focus::password);
    h.card.key(key_event(XKB_KEY_Tab));
    CHECK(h.card.focus() == NetworkAuthCard::Focus::username);
}

TEST_CASE("network auth card: strips Unicode bidi overrides and C1 controls from server text") {
    CardHarness h;
    // Includes LRM (U+200E), RLM (U+200F), LRE..RLO (U+202A..U+202E), LRI..PDI (U+2066..U+2069),
    // and C1 controls (U+0080, U+009B).
    const std::string dirty_msg =
        "Host \xE2\x80\xAE"
        "fake\xE2\x80\xAC \xE2\x81\xA6"
        "iso\xE2\x81\xA9 \xE2\x80\x8E"
        "a\xE2\x80\x8F"
        "b\n"
        "SHA256: \xC2\x80"
        "ab:\xC2\x9B"
        "cd Łódź";
    h.card.open_question({.server = "nas\xE2\x80\xAE.local\xC2\x85",
                          .message = dirty_msg,
                          .choices = {"Log\xE2\x80\xAE In\xC2\x9B", "Cancel\xE2\x81\xA7"}});

    CHECK(h.card.title() == "Connect to “nas.local”");
    CHECK(h.card.question_text() == "Host fake iso ab\nSHA256: ab:cd Łódź");
    CHECK(h.card.choices() == std::vector<std::string>{"Log In", "Cancel"});
}

TEST_CASE(
    "network auth card: password prompt shows sanitized bounded gvfs text and resets on "
    "different prompt") {
    CardHarness h;
    const std::string dirty_prompt =
        "Authentication Required\r\n"
        "Enter proxy \xE2\x80\xAE"
        "password\xE2\x80\xAC:\xC2\x9B";
    h.card.open_password({.server = "cloud.example",
                          .message = dirty_prompt,
                          .username = "alice",
                          .need_username = true,
                          .need_password = true,
                          .allow_remember = true});
    CHECK(h.card.title() == "Connect to “cloud.example”");
    CHECK(h.card.message() == "Authentication Required\nEnter proxy password:");
    CHECK(h.card.problem().empty());

    // Long prompt text is bounded and keeps an ellipsis.
    h.card.open_password({.server = "cloud.example",
                          .message = std::string(1024, 'x'),
                          .need_password = true,
                          .allow_remember = true});
    CHECK(h.card.message().size() < 600);
    CHECK(h.card.message().ends_with("…"));

    // Tick Remember password and type a secret, then receive a different prompt (retry = false):
    // password must be empty, Remember unchecked, username reset, and no Authentication failed.
    h.card.open_password({.server = "cloud.example",
                          .message = "Authentication Required\nEnter password for “WebDAV share”:",
                          .username = "alice",
                          .need_username = true,
                          .need_password = true,
                          .allow_remember = true});
    h.type("server-secret");
    h.card.key(key_event(XKB_KEY_Tab));  // remember
    REQUIRE(h.card.focus() == NetworkAuthCard::Focus::remember);
    h.card.key(key_event(XKB_KEY_space, " "));
    REQUIRE(h.card.remember());
    REQUIRE(h.card.typed() == 13);

    h.card.open_password({.server = "cloud.example",
                          .message = "Authentication Required\nEnter proxy password:",
                          .username = "",
                          .need_username = true,
                          .need_password = true,
                          .allow_remember = true,
                          .retry = false});
    CHECK(h.card.title() == "Connect to “cloud.example”");
    CHECK(h.card.message() == "Authentication Required\nEnter proxy password:");
    CHECK(h.card.typed() == 0);
    CHECK_FALSE(h.card.remember());
    CHECK(h.card.username().empty());
    CHECK(h.card.problem().empty());
}
