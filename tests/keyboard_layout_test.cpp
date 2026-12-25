// Shortcuts on non-Latin layouts: Ctrl+С on a Russian layout is Ctrl+C. Keymaps written out here
// in full, so the test reads no xkeyboard-config files.
#include <cstdint>
#include <format>
#include <string>
#include <string_view>
#include <vector>
#include <xkbcommon/xkbcommon-keysyms.h>
#include <xkbcommon/xkbcommon.h>

#include <doctest/doctest.h>

#include "nordend/ui/seat.hpp"

using nordend::ui::latin_layouts;
using nordend::ui::shortcut_keysym;
using nordend::ui::XkbPtr;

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
