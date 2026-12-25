#include "cli.hpp"

#include <charconv>
#include <cstddef>
#include <format>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace nordend::app {
namespace {

// Reads argv[i] (and its values) when it is a --pick option: true, i on its last value. `error`
// says what is wrong when false and it was one. Sets `has_sub_option` for any option other than
// `--pick` itself (including `--current-filter 0` or empty-string values).
bool read_pick_option(std::span<const std::string_view> argv, std::size_t& i, PickArgs& args,
                      bool& has_sub_option, std::string& error) {
    const std::string_view arg = argv[i];
    const auto value = [&](std::string& into) {
        if (i + 1 >= argv.size()) {
            error = std::format("{} needs a value", arg);
            return false;
        }
        into = std::string{argv[++i]};
        return true;
    };
    views::Browser::Pick& pick = args.pick;
    if (arg == "--pick") {
        args.asked = true;
        return true;
    }
    if (arg == "--multiple") {
        pick.multiple = true;
    } else if (arg == "--folders") {
        pick.folders = true;
    } else if (arg == "--title") {
        if (!value(args.title)) {
            return false;
        }
    } else if (arg == "--accept-label") {
        if (!value(pick.accept_label)) {
            return false;
        }
    } else if (arg == "--parent") {
        if (!value(args.parent)) {
            return false;
        }
    } else if (arg == "--save") {
        pick.save = true;
    } else if (arg == "--name") {
        if (!value(pick.name)) {
            return false;
        }
    } else if (arg == "--file") {
        pick.files.emplace_back();
        if (!value(pick.files.back())) {
            return false;
        }
    } else if (arg == "--choice") {
        views::Browser::Choice& choice = pick.choices.emplace_back();
        if (!value(choice.id) || !value(choice.label) || !value(choice.selected)) {
            return false;
        }
    } else if (arg == "--option") {
        if (pick.choices.empty()) {
            error = "--option goes after a --choice";
            return false;
        }
        std::pair<std::string, std::string> option;
        if (!value(option.first) || !value(option.second)) {
            return false;
        }
        pick.choices.back().options.push_back(std::move(option));
    } else if (arg == "--filter") {
        pick.filters.emplace_back();
        if (!value(pick.filters.back().label)) {
            return false;
        }
    } else if (arg == "--glob" || arg == "--mime") {
        if (pick.filters.empty()) {
            error = std::format("{} goes after a --filter", arg);
            return false;
        }
        std::string pattern;
        if (!value(pattern)) {
            return false;
        }
        (arg == "--glob" ? pick.filters.back().globs : pick.filters.back().types)
            .push_back(std::move(pattern));
    } else if (arg == "--current-filter") {
        std::string number;
        if (!value(number)) {
            return false;
        }
        const auto [end, failed] =
            std::from_chars(number.data(), number.data() + number.size(), pick.filter);
        if (failed != std::errc{} || end != number.data() + number.size()) {
            error = std::format("--current-filter wants a number, not '{}'", number);
            return false;
        }
    } else {
        return false;
    }
    has_sub_option = true;
    return true;
}

bool equals_ascii_lower(std::string_view text, std::string_view lower) noexcept {
    if (text.size() != lower.size()) {
        return false;
    }
    for (std::size_t i = 0; i < text.size(); ++i) {
        char c = text[i];
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
        if (c != lower[i]) {
            return false;
        }
    }
    return true;
}

}  // namespace

bool env_enables_software_render(const char* value) noexcept {
    if (value == nullptr || *value == '\0') {
        return false;
    }
    const std::string_view text{value};
    return text == "1" || equals_ascii_lower(text, "true") || equals_ascii_lower(text, "t") ||
           equals_ascii_lower(text, "yes") || equals_ascii_lower(text, "y");
}

SoftwareRenderSource resolve_software_render(bool flag, bool config_software,
                                             bool env_software) noexcept {
    if (flag) {
        return SoftwareRenderSource::flag;
    }
    if (config_software) {
        return SoftwareRenderSource::config;
    }
    if (env_software) {
        return SoftwareRenderSource::environment;
    }
    return SoftwareRenderSource::none;
}

std::string_view software_render_source_label(SoftwareRenderSource source) noexcept {
    switch (source) {
        case SoftwareRenderSource::flag:
            return "--software";
        case SoftwareRenderSource::config:
            return "[render] software";
        case SoftwareRenderSource::environment:
            return "LIBGL_ALWAYS_SOFTWARE";
        case SoftwareRenderSource::none:
            break;
    }
    return {};
}

std::expected<CliArgs, std::string> parse_args(std::span<const std::string_view> argv) {
    CliArgs args;
    bool only_paths = false;  // after "--"
    bool has_start_dir = false;
    bool has_pick_sub_option = false;
    std::size_t command_count = 0;

    const auto set_command = [&](Command cmd) -> std::expected<void, std::string> {
        if (command_count > 0 && args.command != cmd) {
            return std::unexpected(std::string{"those options cannot be used together"});
        }
        args.command = cmd;
        ++command_count;
        return {};
    };

    for (std::size_t i = 0; i < argv.size(); ++i) {
        const std::string_view arg = argv[i];
        if (only_paths || (args.reveal && !arg.starts_with('-'))) {
            if (!args.reveal) {
                if (has_start_dir) {
                    return std::unexpected(std::string{"one folder at a time, without --reveal"});
                }
                args.start_dir = arg;
                has_start_dir = true;
            } else {
                args.reveal_items.emplace_back(arg);
            }
            continue;
        }
        if (arg == "--") {
            only_paths = true;
            continue;
        }
        if (arg == "--activate") {
            args.activate = true;
            continue;
        }
        if (arg == "--new-window") {
            args.new_window = true;
            continue;
        }
        if (arg == "--reveal" || arg == "--properties") {
            args.reveal = true;
            args.reveal_details = args.reveal_details || arg == "--properties";
            continue;
        }
        if (arg == "--set-file-manager") {
            if (const auto ok = set_command(Command::set_file_manager); !ok) {
                return std::unexpected(ok.error());
            }
            continue;
        }
        if (arg == "--unset-file-manager") {
            if (const auto ok = set_command(Command::unset_file_manager); !ok) {
                return std::unexpected(ok.error());
            }
            continue;
        }
        if (arg == "--version") {
            if (const auto ok = set_command(Command::version); !ok) {
                return std::unexpected(ok.error());
            }
            continue;
        }
        if (arg == "--about") {
            if (const auto ok = set_command(Command::about); !ok) {
                return std::unexpected(ok.error());
            }
            continue;
        }
        if (arg == "--help" || arg == "-h") {
            if (const auto ok = set_command(Command::help); !ok) {
                return std::unexpected(ok.error());
            }
            continue;
        }
        if (arg == "--set-file-chooser") {
            if (const auto ok = set_command(Command::set_file_chooser); !ok) {
                return std::unexpected(ok.error());
            }
            continue;
        }
        if (arg == "--unset-file-chooser") {
            if (const auto ok = set_command(Command::unset_file_chooser); !ok) {
                return std::unexpected(ok.error());
            }
            continue;
        }
        if (arg == "--check-config") {
            if (const auto ok = set_command(Command::check_config); !ok) {
                return std::unexpected(ok.error());
            }
            continue;
        }
        std::string pick_error;
        if (read_pick_option(argv, i, args.pick, has_pick_sub_option, pick_error)) {
            continue;
        }
        if (!pick_error.empty()) {
            return std::unexpected(std::move(pick_error));
        }
        if (arg == "--software") {
            args.software = true;
            continue;
        }
        if (arg == "--test-scene") {
            args.test_scene = true;
        } else if (arg == "--config") {
            if (i + 1 >= argv.size()) {
                return std::unexpected(std::string{"--config needs a file"});
            }
            const std::string_view value = argv[++i];
            if (value.empty() || value.ends_with('/') || value == "." || value == ".." ||
                value.ends_with("/.") || value.ends_with("/..")) {
                return std::unexpected(std::string{"--config needs a file, not a folder"});
            }
            args.config_path = value;
        } else if (!arg.starts_with('-')) {
            if (has_start_dir) {
                return std::unexpected(std::string{"one folder at a time, without --reveal"});
            }
            args.start_dir = arg;
            has_start_dir = true;
        } else {
            return std::unexpected(std::format("unknown option '{}'", arg));
        }
    }

    const bool pick = args.pick.asked;
    const bool any_pick = pick || has_pick_sub_option;

    if (args.activate && args.new_window) {
        return std::unexpected(std::string{"--activate and --new-window cannot be used together"});
    }
    if (args.activate &&
        (args.command != Command::window || any_pick || args.reveal || args.test_scene)) {
        return std::unexpected(
            std::string{"--activate can only be used when opening a normal window"});
    }
    if (args.new_window &&
        (args.command != Command::window || any_pick || args.reveal || args.test_scene)) {
        return std::unexpected(
            std::string{"--new-window can only be used when opening a normal window"});
    }
    if (args.command != Command::window && (any_pick || args.reveal || args.test_scene)) {
        return std::unexpected(std::string{"those options cannot be used together"});
    }
    if (args.reveal && (pick || args.test_scene || has_start_dir || args.reveal_items.empty())) {
        return std::unexpected(std::string{"--reveal and --properties take paths, nothing else"});
    }
    if (!pick && has_pick_sub_option) {
        return std::unexpected(std::string{"those options go with --pick"});
    }
    if (pick && args.test_scene) {
        return std::unexpected(std::string{"--pick shows a folder, not the test scene"});
    }
    return args;
}

std::expected<CliArgs, std::string> parse_args(int argc, const char* const* argv) {
    std::vector<std::string_view> views;
    if (argc > 1) {
        views.reserve(static_cast<std::size_t>(argc - 1));
        for (int i = 1; i < argc; ++i) {
            views.emplace_back(argv[i]);
        }
    }
    return parse_args(views);
}

std::vector<std::string> folder_chooser_args(const CliArgs& args, std::string title,
                                             const std::filesystem::path& start) {
    std::vector<std::string> out;
    out.reserve(9);
    out.emplace_back("--pick");
    out.emplace_back("--folders");
    out.emplace_back("--title");
    out.push_back(std::move(title));
    if (!args.config_path.empty()) {
        out.emplace_back("--config");
        out.push_back(args.config_path.string());
    }
    if (args.software) {
        out.emplace_back("--software");
    }
    out.emplace_back("--");
    out.push_back(start.string());
    return out;
}

}  // namespace nordend::app
