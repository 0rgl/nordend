// Fuzzes settings.toml overlay parsing, serialization and round-trip onto a non-default Config.
#include <cstddef>
#include <cstdint>
#include <expected>
#include <string>
#include <string_view>

#include "nordend/core/config.hpp"
#include "nordend/core/settings_overlay.hpp"
#include "nordend/core/utf8.hpp"

namespace {

void require(bool condition) {
    if (!condition) {
        __builtin_trap();
    }
}

nordend::core::Config make_base_config() {
    using nordend::core::Config;
    Config base;
    base.font.family = "Inter";
    base.font.monospace = "JetBrains Mono";
    base.font.size = 16.0F;
    base.pointer.double_click_ms = 350;
    base.pointer.double_click_distance = 7;
    base.window.title_bar = Config::Window::TitleBar::compositor;
    base.window.background_opacity = 0.85F;
    base.window.corner_radius = 6;
    base.window.activate_existing = true;
    base.icon.follow_accent = false;
    base.terminal.program = "foot";
    base.terminal.args = {"--maximized"};
    base.open.programs = false;
    base.view.per_folder = true;
    base.view.scrollbar_always_visible = true;
    base.view.alternate_rows = true;
    base.view.split_view = true;
    base.syntax.colours.at(0) = 0x112233U;
    base.syntax.background = 0x010203U;
    base.sidebar.tree = true;
    base.sidebar.places_order = {"home", "downloads"};
    base.sidebar.places_hidden = {"music"};
    base.sidebar.drives_order = {"/mnt/data"};
    base.sidebar.drives_hidden = {"/mnt/backup"};
    base.thumbnails.skip = {"~/Private"};
    base.thumbnails.skip_removable = false;
    base.render.software = true;
    Config::Action action;
    action.name = "Check";
    action.exec = {"echo", "%F"};
    base.actions.push_back(std::move(action));
    return base;
}

bool same_config(const nordend::core::Config& a, const nordend::core::Config& b) {
    if (a.font.family != b.font.family || a.font.monospace != b.font.monospace ||
        a.font.size != b.font.size || a.pointer.double_click_ms != b.pointer.double_click_ms ||
        a.pointer.double_click_distance != b.pointer.double_click_distance ||
        a.icon.follow_accent != b.icon.follow_accent || a.window.title_bar != b.window.title_bar ||
        a.window.background_opacity != b.window.background_opacity ||
        a.window.corner_radius != b.window.corner_radius ||
        a.window.activate_existing != b.window.activate_existing ||
        a.terminal.program != b.terminal.program || a.terminal.args != b.terminal.args ||
        a.open.programs != b.open.programs || a.view.per_folder != b.view.per_folder ||
        a.view.scrollbar_always_visible != b.view.scrollbar_always_visible ||
        a.view.alternate_rows != b.view.alternate_rows || a.view.split_view != b.view.split_view ||
        a.syntax != b.syntax || a.sidebar.tree != b.sidebar.tree ||
        a.sidebar.places_order != b.sidebar.places_order ||
        a.sidebar.places_hidden != b.sidebar.places_hidden ||
        a.sidebar.drives_order != b.sidebar.drives_order ||
        a.sidebar.drives_hidden != b.sidebar.drives_hidden ||
        a.thumbnails.skip != b.thumbnails.skip ||
        a.thumbnails.skip_removable != b.thumbnails.skip_removable ||
        a.render.software != b.render.software || a.actions.size() != b.actions.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.actions.size(); ++i) {
        if (a.actions.at(i).name != b.actions.at(i).name ||
            a.actions.at(i).exec != b.actions.at(i).exec) {
            return false;
        }
    }
    return true;
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(  // NOLINT(readability-identifier-naming)
    const std::uint8_t* data, std::size_t size) {
    constexpr std::size_t max_input = 65536;
    if (size > max_input) {
        return 0;
    }

    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): libFuzzer gives uint8_t*
    const std::string_view text{reinterpret_cast<const char*>(data), size};
    const nordend::core::Config base = make_base_config();

    const nordend::core::ConfigResult first =
        nordend::core::parse_config(text, "fuzz.toml", base, nordend::core::ConfigMode::overlay);
    const nordend::core::SettingsOverlayResult parsed =
        nordend::core::parse_settings_overlay(text, "fuzz.toml");

    require(first.from_file == parsed.from_file);

    // Non-scalar fields must never be modified by an overlay.
    require(first.config.terminal.args == base.terminal.args);
    require(first.config.sidebar.places_order == base.sidebar.places_order);
    require(first.config.sidebar.places_hidden == base.sidebar.places_hidden);
    require(first.config.sidebar.drives_order == base.sidebar.drives_order);
    require(first.config.sidebar.drives_hidden == base.sidebar.drives_hidden);
    require(first.config.thumbnails.skip == base.thumbnails.skip);
    require(first.config.actions.size() == base.actions.size());

    // Direct application of the parsed overlay must match parse_config(..., overlay).
    nordend::core::Config applied = base;
    nordend::core::apply_settings_overlay(parsed.overlay, applied);
    require(same_config(first.config, applied));

    // Serializing the parsed overlay must always succeed and round-trip cleanly.
    const std::expected<std::string, std::string> serialized =
        nordend::core::format_settings_overlay(parsed.overlay);
    require(serialized.has_value());
    require(nordend::core::valid_utf8(*serialized));

    const nordend::core::ConfigResult second = nordend::core::parse_config(
        *serialized, "roundtrip.toml", base, nordend::core::ConfigMode::overlay);
    require(second.from_file);
    require(second.problems.empty());
    require(same_config(first.config, second.config));

    const nordend::core::SettingsOverlayResult reparsed =
        nordend::core::parse_settings_overlay(*serialized, "roundtrip.toml");
    require(reparsed.from_file);
    require(reparsed.problems.empty());
    require(reparsed.overlay == parsed.overlay);

    const std::expected<std::string, std::string> canonical =
        nordend::core::format_settings_overlay(reparsed.overlay);
    require(canonical.has_value());
    require(*canonical == *serialized);
    return 0;
}
