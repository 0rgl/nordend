// Shortcuts on non-Latin layouts: Ctrl+С on a Russian layout is Ctrl+C. Keymaps written out here
// in full, so the test reads no xkeyboard-config files.
#include <array>
#include <cstdint>
#include <format>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <xkbcommon/xkbcommon-keysyms.h>
#include <xkbcommon/xkbcommon.h>

#include <doctest/doctest.h>

#include "nordend/ui/seat.hpp"
#include "nordend/views/shortcuts.hpp"

using nordend::ui::KeyEvent;
using nordend::ui::latin_layouts;
using nordend::ui::modifiers_of;
using nordend::ui::normalize_keypad_keysym;
using nordend::ui::shifted_digit;
using nordend::ui::shortcut_keysym;
using nordend::ui::XkbPtr;
using nordend::views::Command;
using nordend::views::command_for;
using nordend::views::listed;
using nordend::views::resolve_shortcut;
namespace scope = nordend::views::scope;

namespace {

// Evdev codes + 8, as compositors send them.
constexpr xkb_keycode_t kKeyA = 38;
constexpr xkb_keycode_t kKeyC = 54;
constexpr xkb_keycode_t kKey1 = 10;
constexpr xkb_keycode_t kKeyF5 = 71;

// Each layout: what the A, C and 1 keys give, without and with Shift.
struct Layout {
    std::string_view a;
    std::string_view c;
    std::string_view one;
};

std::string keymap_text(const std::vector<Layout>& layouts) {
    std::string a;
    std::string c;
    std::string one;
    std::size_t group = 1;
    for (const Layout& layout : layouts) {
        const std::string_view comma = group == 1 ? "" : ", ";
        a += std::format("{}symbols[Group{}] = [ {} ]", comma, group, layout.a);
        c += std::format("{}symbols[Group{}] = [ {} ]", comma, group, layout.c);
        one += std::format("{}symbols[Group{}] = [ {} ]", comma, group, layout.one);
        ++group;
    }
    return std::format(R"(xkb_keymap {{
    xkb_keycodes {{
        minimum = 8;
        maximum = 255;
        <LCTL> = 37;
        <LFSH> = 50;
        <AC01> = {};
        <AB03> = {};
        <AE01> = {};
        <FK05> = {};
    }};
    xkb_types {{
        type "ONE_LEVEL" {{
            modifiers = none;
            level_name[Level1] = "Any";
        }};
        type "ALPHABETIC" {{
            modifiers = Shift;
            map[Shift] = Level2;
            level_name[Level1] = "Base";
            level_name[Level2] = "Caps";
        }};
    }};
    xkb_compat {{
        interpret Any + AnyOf(all) {{
            action = SetMods(modifiers = modMapMods);
        }};
    }};
    xkb_symbols {{
        key <LCTL> {{ type = "ONE_LEVEL", [ Control_L ] }};
        key <LFSH> {{ type = "ONE_LEVEL", [ Shift_L ] }};
        key <AC01> {{ type = "ALPHABETIC", {} }};
        key <AB03> {{ type = "ALPHABETIC", {} }};
        key <AE01> {{ type = "ALPHABETIC", {} }};
        key <FK05> {{ type = "ONE_LEVEL", [ F5 ] }};
        modifier_map Control {{ <LCTL> }};
        modifier_map Shift {{ <LFSH> }};
    }};
}};
)",
                       kKeyA, kKeyC, kKey1, kKeyF5, a, c, one);
}

constexpr Layout kUs{.a = "a, A", .c = "c, C", .one = "1, exclam"};
constexpr Layout kRu{
    .a = "Cyrillic_ef, Cyrillic_EF", .c = "Cyrillic_es, Cyrillic_ES", .one = "1, exclam"};
// Not Latin, with ASCII on a letter's key, as Greek has ; on Q and Hebrew ' on W.
constexpr Layout kGr{.a = "Greek_alpha, Greek_ALPHA", .c = "semicolon, colon", .one = "1, exclam"};
// Latin with symbols on the digits' keys, the digits with Shift.
constexpr Layout kFr{.a = "a, A", .c = "c, C", .one = "ampersand, 1"};
// Latin, with letters beyond Latin-1 (Czech has ě on the 2 key) and within it (German's ö).
constexpr Layout kCz{.a = "a, A", .c = "ecaron, Ecaron", .one = "plus, 1"};
constexpr Layout kDe{.a = "a, A", .c = "odiaeresis, Odiaeresis", .one = "1, exclam"};

// A keymap and its state, the layout and modifiers set as the compositor would.
struct Keyboard {
    XkbPtr<xkb_context, xkb_context_unref> context{xkb_context_new(static_cast<xkb_context_flags>(
        XKB_CONTEXT_NO_DEFAULT_INCLUDES | XKB_CONTEXT_NO_ENVIRONMENT_NAMES))};
    XkbPtr<xkb_keymap, xkb_keymap_unref> keymap;
    XkbPtr<xkb_state, xkb_state_unref> state;

    explicit Keyboard(const std::vector<Layout>& layouts) {
        REQUIRE(context);
        keymap.reset(xkb_keymap_new_from_string(context.get(), keymap_text(layouts).c_str(),
                                                XKB_KEYMAP_FORMAT_TEXT_V1,
                                                XKB_KEYMAP_COMPILE_NO_FLAGS));
        REQUIRE(keymap);
        state.reset(xkb_state_new(keymap.get()));
        REQUIRE(state);
    }

    void hold(xkb_layout_index_t layout, bool ctrl, bool shift) const {
        std::uint32_t mods = 0;
        if (ctrl) {
            mods |= 1U << xkb_keymap_mod_get_index(keymap.get(), XKB_MOD_NAME_CTRL);
        }
        if (shift) {
            mods |= 1U << xkb_keymap_mod_get_index(keymap.get(), XKB_MOD_NAME_SHIFT);
        }
        xkb_state_update_mask(state.get(), mods, 0, 0, 0, 0, layout);
    }

    // What shortcuts see for this key now.
    [[nodiscard]] xkb_keysym_t press(xkb_keycode_t key) const {
        return shortcut_keysym(state.get(), key, xkb_state_key_get_one_sym(state.get(), key),
                               latin_layouts(keymap.get()));
    }
};

}  // namespace

TEST_CASE("keyboard layouts: Ctrl+С on a Russian layout is Ctrl+C, at the same level") {
    const Keyboard keyboard{{kUs, kRu}};
    CHECK(latin_layouts(keyboard.keymap.get()) == 0b01U);

    keyboard.hold(1, true, false);
    CHECK(xkb_state_key_get_one_sym(keyboard.state.get(), kKeyC) == XKB_KEY_Cyrillic_es);
    CHECK(keyboard.press(kKeyC) == XKB_KEY_c);
    CHECK(keyboard.press(kKeyA) == XKB_KEY_a);
    keyboard.hold(1, true, true);
    CHECK(keyboard.press(kKeyC) == XKB_KEY_C);
    // Keys that are not characters stay what they are.
    CHECK(keyboard.press(kKeyF5) == XKB_KEY_F5);

    // On the Latin layout itself nothing changes.
    keyboard.hold(0, true, false);
    CHECK(keyboard.press(kKeyC) == XKB_KEY_c);
}

TEST_CASE("keyboard layouts: the Latin layout found wherever it is in the list") {
    const Keyboard keyboard{{kRu, kUs}};
    CHECK(latin_layouts(keyboard.keymap.get()) == 0b10U);
    keyboard.hold(0, true, false);
    CHECK(keyboard.press(kKeyC) == XKB_KEY_c);
}

TEST_CASE("keyboard layouts: on a layout that is not Latin, ASCII on a letter's key is read too") {
    const Keyboard keyboard{{kUs, kGr}};
    keyboard.hold(1, true, false);
    CHECK(xkb_state_key_get_one_sym(keyboard.state.get(), kKeyC) == XKB_KEY_semicolon);
    CHECK(keyboard.press(kKeyC) == XKB_KEY_c);
}

TEST_CASE("keyboard layouts: Latin layouts keep their own keys, and so does a keymap with none") {
    const Keyboard russian{{kRu}};
    CHECK(latin_layouts(russian.keymap.get()) == 0U);
    russian.hold(0, true, false);
    CHECK(russian.press(kKeyC) == XKB_KEY_Cyrillic_es);

    // Czech's ě and German's ö alike: never read as the US layout's keys.
    const Keyboard czech{{kUs, kCz}};
    CHECK(latin_layouts(czech.keymap.get()) == 0b11U);
    czech.hold(1, true, false);
    CHECK(czech.press(kKeyC) == XKB_KEY_ecaron);
    const Keyboard german{{kUs, kDe}};
    german.hold(1, true, false);
    CHECK(german.press(kKeyC) == XKB_KEY_odiaeresis);
}

TEST_CASE("keyboard layouts: digits the active layout gives stay, whatever the Latin one has") {
    // Alt+1 switches to the first tab: on French the 1 key gives & unless Shift is held.
    const Keyboard keyboard{{kFr, kRu}};
    keyboard.hold(1, true, false);
    CHECK(keyboard.press(kKey1) == XKB_KEY_1);
    CHECK(keyboard.press(kKeyC) == XKB_KEY_c);
}

TEST_CASE("keyboard focus: leave clears held modifiers and enter restores keys held on return") {
    using nordend::ui::apply_entered_keys;
    using nordend::ui::clear_depressed_modifiers;
    using nordend::ui::Modifiers;
    using nordend::ui::modifiers_of;

    const Keyboard keyboard{{kUs, kRu}};
    // Ctrl held on layout 1 (Russian) when focus leaves.
    keyboard.hold(1, true, false);
    REQUIRE(modifiers_of(keyboard.state.get()) == Modifiers{.ctrl = true});

    clear_depressed_modifiers(keyboard.state.get());
    CHECK(modifiers_of(keyboard.state.get()) == Modifiers{});
    CHECK(xkb_state_serialize_layout(keyboard.state.get(), XKB_STATE_LAYOUT_EFFECTIVE) == 1);

    // Focus returns with no modifier keys held: modifiers stay clear.
    const std::vector<std::uint32_t> none;
    apply_entered_keys(keyboard.state.get(), none);
    CHECK(modifiers_of(keyboard.state.get()) == Modifiers{});
    CHECK(xkb_state_serialize_layout(keyboard.state.get(), XKB_STATE_LAYOUT_EFFECTIVE) == 1);

    // Focus returns while Ctrl (evdev 29 = keycode 37 - 8) and Shift (evdev 42 = 50 - 8) are held.
    const std::vector<std::uint32_t> held{29, 42};
    apply_entered_keys(keyboard.state.get(), held);
    CHECK(modifiers_of(keyboard.state.get()) == Modifiers{.ctrl = true, .shift = true});
    CHECK(xkb_state_serialize_layout(keyboard.state.get(), XKB_STATE_LAYOUT_EFFECTIVE) == 1);

    // The same keys held through another leave and return.
    clear_depressed_modifiers(keyboard.state.get());
    apply_entered_keys(keyboard.state.get(), held);
    CHECK(modifiers_of(keyboard.state.get()) == Modifiers{.ctrl = true, .shift = true});
}

namespace {

// Evdev 2..11 + 8 = 10..19 for AE01..AE10.
constexpr xkb_keycode_t kKeyAE01 = 10;
using DigitRow = std::array<std::string_view, 10>;

constexpr DigitRow kFrRow{"ampersand, 1, onesuperior", "eacute, 2, asciitilde",
                          "quotedbl, 3, numbersign",   "apostrophe, 4, braceleft",
                          "parenleft, 5, bracketleft", "minus, 6, bar",
                          "egrave, 7, grave",          "underscore, 8, backslash",
                          "ccedilla, 9, asciicircum",  "agrave, 0, at"};
constexpr DigitRow kCzRow{"plus, 1, exclam",      "ecaron, 2, at",       "scaron, 3, numbersign",
                          "ccaron, 4, dollar",    "rcaron, 5, percent",  "zcaron, 6, asciicircum",
                          "yacute, 7, ampersand", "aacute, 8, asterisk", "iacute, 9, braceleft",
                          "eacute, 0, braceright"};
constexpr DigitRow kUsRow{"1, exclam, 1",    "2, at, 2",       "3, numbersign, 3",
                          "4, dollar, 4",    "5, percent, 5",  "6, asciicircum, 6",
                          "7, ampersand, 7", "8, asterisk, 8", "9, parenleft, 9",
                          "0, parenright, 0"};

struct DigitRowKeyboard {
    XkbPtr<xkb_context, xkb_context_unref> context{xkb_context_new(static_cast<xkb_context_flags>(
        XKB_CONTEXT_NO_DEFAULT_INCLUDES | XKB_CONTEXT_NO_ENVIRONMENT_NAMES))};
    XkbPtr<xkb_keymap, xkb_keymap_unref> keymap;
    XkbPtr<xkb_state, xkb_state_unref> state;

    explicit DigitRowKeyboard(const DigitRow& row) {
        REQUIRE(context);
        std::string codes;
        std::string syms;
        for (std::size_t i = 0; i < row.size(); ++i) {
            codes += std::format(" <AE{:02}> = {};", i + 1, kKeyAE01 + i);
            syms += std::format(" key <AE{:02}> {{ type = \"THREE\", [ {} ] }};", i + 1, row.at(i));
        }
        const std::string text = std::format(R"(xkb_keymap {{
    xkb_keycodes {{
        minimum = 8; maximum = 255;
        <LCTL> = 37; <LFSH> = 50; <LALT> = 64; <RALT> = 108; <AC01> = 38;{}
    }};
    xkb_types {{
        type "ONE_LEVEL" {{ modifiers = none; level_name[Level1] = "Any"; }};
        type "THREE" {{
            modifiers = Shift + Mod5;
            map[None] = Level1; map[Shift] = Level2; map[Mod5] = Level3;
            level_name[Level1] = "Base"; level_name[Level2] = "Shift"; level_name[Level3] = "AltGr";
        }};
    }};
    xkb_compat {{ interpret Any + AnyOf(all) {{ action = SetMods(modifiers = modMapMods); }}; }};
    xkb_symbols {{
        key <LCTL> {{ type = "ONE_LEVEL", [ Control_L ] }};
        key <LFSH> {{ type = "ONE_LEVEL", [ Shift_L ] }};
        key <LALT> {{ type = "ONE_LEVEL", [ Alt_L ] }};
        key <RALT> {{ type = "ONE_LEVEL", [ ISO_Level3_Shift ] }};
        key <AC01> {{ type = "ONE_LEVEL", [ a ] }};{}
        modifier_map Control {{ <LCTL> }}; modifier_map Shift {{ <LFSH> }};
        modifier_map Mod1 {{ <LALT> }}; modifier_map Mod5 {{ <RALT> }};
    }};
}};)",
                                             codes, syms);
        keymap.reset(xkb_keymap_new_from_string(
            context.get(), text.c_str(), XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS));
        REQUIRE(keymap);
        state.reset(xkb_state_new(keymap.get()));
        REQUIRE(state);
    }

    void hold(bool ctrl, bool alt, bool shift = false, bool altgr = false) const {
        std::uint32_t mods = 0;
        const auto add = [&](bool on, const char* name) {
            mods |= on ? (1U << xkb_keymap_mod_get_index(keymap.get(), name)) : 0U;
        };
        add(ctrl, XKB_MOD_NAME_CTRL);
        add(alt, XKB_MOD_NAME_ALT);
        add(shift, XKB_MOD_NAME_SHIFT);
        add(altgr, "Mod5");
        xkb_state_update_mask(state.get(), mods, 0, 0, 0, 0, 0);
    }

    [[nodiscard]] KeyEvent press(xkb_keycode_t key) const {
        KeyEvent event;
        event.keysym = xkb_state_key_get_one_sym(state.get(), key);
        event.modifiers = modifiers_of(state.get());
        std::array<char, 64> buffer{};
        xkb_state_key_get_utf8(state.get(), key, buffer.data(), buffer.size());
        event.text = buffer.data();
        if (event.modifiers.ctrl || event.modifiers.alt || event.modifiers.super) {
            event.keysym =
                shortcut_keysym(state.get(), key, event.keysym, latin_layouts(keymap.get()));
            event.digit_keysym = shifted_digit(state.get(), key, event.keysym);
        }
        return event;
    }
};

}  // namespace

TEST_CASE("keyboard layouts: Ctrl and Alt with digit keys on shifted-digit layouts") {
    const auto resolve = [](const KeyEvent& ev) { return resolve_shortcut(ev, scope::kViews); };
    const auto check_tabs = [&](const DigitRowKeyboard& kb) {
        kb.hold(false, true);
        for (xkb_keysym_t i = 0; i < 9; ++i) {
            const KeyEvent tab = resolve(kb.press(kKeyAE01 + i));
            CHECK(command_for(tab) == Command::select_tab);
            CHECK(tab.keysym == XKB_KEY_1 + i);
        }
    };

    const DigitRowKeyboard fr{kFrRow};
    fr.hold(true, false);
    CHECK(command_for(resolve(fr.press(kKeyAE01 + 0))) == Command::columns_view);
    CHECK(command_for(resolve(fr.press(kKeyAE01 + 1))) == Command::grid_view);
    CHECK(command_for(resolve(fr.press(kKeyAE01 + 2))) == Command::details_view);
    CHECK(resolve(fr.press(kKeyAE01 + 5)).keysym == XKB_KEY_minus);
    const KeyEvent fr0 = resolve(fr.press(kKeyAE01 + 9));
    CHECK(fr0.keysym == XKB_KEY_0);
    CHECK(listed(fr0, scope::kViews));
    check_tabs(fr);
    fr.hold(false, false);
    CHECK(fr.press(kKeyAE01).text == "&");
    CHECK(fr.press(kKeyAE01).digit_keysym == XKB_KEY_NoSymbol);
    fr.hold(false, false, false, true);
    CHECK(fr.press(kKeyAE01 + 1).text == "~");
    CHECK(fr.press(kKeyAE01 + 1).digit_keysym == XKB_KEY_NoSymbol);
    fr.hold(true, false, false, true);
    CHECK(fr.press(kKeyAE01 + 1).digit_keysym == XKB_KEY_NoSymbol);

    // Czech: key 1 is +, so Ctrl+key 1 stays zoom in while Ctrl+2/3/0 and Alt+1..9 use digits.
    const DigitRowKeyboard cz{kCzRow};
    cz.hold(true, false);
    const KeyEvent cz1 = resolve(cz.press(kKeyAE01));
    CHECK(cz1.keysym == XKB_KEY_plus);
    CHECK(command_for(cz1) == Command::none);
    CHECK(listed(cz1, scope::kViews));
    CHECK(command_for(resolve(cz.press(kKeyAE01 + 1))) == Command::grid_view);
    CHECK(command_for(resolve(cz.press(kKeyAE01 + 2))) == Command::details_view);
    CHECK(resolve(cz.press(kKeyAE01 + 9)).keysym == XKB_KEY_0);
    check_tabs(cz);

    const DigitRowKeyboard us{kUsRow};
    us.hold(true, false);
    CHECK(us.press(kKeyAE01).digit_keysym == XKB_KEY_NoSymbol);
    CHECK(command_for(resolve(us.press(kKeyAE01))) == Command::columns_view);
    CHECK(resolve(us.press(kKeyAE01 + 9)).keysym == XKB_KEY_0);
    check_tabs(us);
}

TEST_CASE("keyboard keypad: navigation keys without Num Lock map to regular keys") {
    constexpr std::array<std::pair<xkb_keysym_t, xkb_keysym_t>, 10> mapped{{
        {XKB_KEY_KP_Home, XKB_KEY_Home},
        {XKB_KEY_KP_End, XKB_KEY_End},
        {XKB_KEY_KP_Left, XKB_KEY_Left},
        {XKB_KEY_KP_Right, XKB_KEY_Right},
        {XKB_KEY_KP_Up, XKB_KEY_Up},
        {XKB_KEY_KP_Down, XKB_KEY_Down},
        {XKB_KEY_KP_Page_Up, XKB_KEY_Page_Up},
        {XKB_KEY_KP_Page_Down, XKB_KEY_Page_Down},
        {XKB_KEY_KP_Insert, XKB_KEY_Insert},
        {XKB_KEY_KP_Delete, XKB_KEY_Delete},
    }};
    for (const auto& [kp, regular] : mapped) {
        CHECK(normalize_keypad_keysym(kp) == regular);
    }
    constexpr std::array<xkb_keysym_t, 5> unchanged{
        XKB_KEY_KP_Enter, XKB_KEY_KP_Add, XKB_KEY_KP_Subtract, XKB_KEY_KP_Decimal, XKB_KEY_KP_Begin,
    };
    for (const xkb_keysym_t sym : unchanged) {
        CHECK(normalize_keypad_keysym(sym) == sym);
    }
    for (xkb_keysym_t sym = XKB_KEY_KP_0; sym <= XKB_KEY_KP_9; ++sym) {
        CHECK(normalize_keypad_keysym(sym) == sym);
    }
}
