#include "nordend/views/state.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <fcntl.h>
#include <format>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <ranges>
#include <sys/file.h>
#include <system_error>
#include <thread>
#include <toml++/toml.hpp>
#include <unistd.h>
#include <unordered_set>
#include <utility>
#include <vector>

#include "nordend/core/file.hpp"
#include "nordend/core/log.hpp"
#include "nordend/core/utf8.hpp"
#include "nordend/fs/measure.hpp"
#include "nordend/fs/search.hpp"
#include "nordend/fs/trash.hpp"

namespace nordend::views {
namespace {

constexpr std::array kModes{std::pair{"columns", State::Mode::columns},
                            std::pair{"grid", State::Mode::grid},
                            std::pair{"details", State::Mode::details}};
constexpr std::array kListSizeWords{
    std::pair{"small", std::size_t{0}}, std::pair{"usual", std::size_t{1}},
    std::pair{"large", std::size_t{2}}, std::pair{"larger", std::size_t{3}},
    std::pair{"largest", std::size_t{4}}};
constexpr std::array kSortKeys{
    std::pair{"name", fs::SortKey::name}, std::pair{"size", fs::SortKey::size},
    std::pair{"modified", fs::SortKey::modified}, std::pair{"type", fs::SortKey::type},
    std::pair{"folder", fs::SortKey::folder}};

// The limits the views themselves keep (Sidebar, InfoPane, DetailsView, WindowOptions).
constexpr float kSidebarMin = 140.0F;
constexpr float kSidebarMax = 400.0F;
constexpr float kInfoMin = 240.0F;
constexpr float kInfoMax = 720.0F;
constexpr float kColumnMin = 48.0F;
constexpr float kColumnMax = 800.0F;
constexpr float kSplitMin = 0.2F;
constexpr float kSplitMax = 0.8F;
constexpr std::int64_t kWindowMin = 320;
constexpr std::int64_t kWindowMax = 16384;

std::string grid_size_choices() {
    std::string choices;
    for (const auto size : kGridIconSizes) {
        if (!choices.empty()) {
            choices += ", ";
        }
        choices += std::to_string(size);
    }
    return choices;
}

class Reader {
public:
    Reader(const toml::table& root, std::string_view source) : root_{root}, source_{source} {}

    void flag(std::string_view key, bool& out) {
        if (const toml::node* node = find(key)) {
            if (const auto value = node->value<bool>()) {
                out = *value;
            } else {
                bad(*node, key, "true or false");
            }
        }
    }

    void number(std::string_view key, float min, float max, float& out) {
        if (const toml::node* node = find(key)) {
            const auto value = node->value<double>();
            if (value && *value >= static_cast<double>(min) && *value <= static_cast<double>(max)) {
                out = static_cast<float>(*value);
            } else {
                bad(*node, key, std::format("a number from {} to {}", min, max));
            }
        }
    }

    void clamped_number(std::string_view key, float min, float max, float& out) {
        if (const toml::node* node = find(key)) {
            const auto value = node->value<double>();
            if (value && std::isfinite(*value) && *value > 0.0) {
                out = std::clamp(static_cast<float>(*value), min, max);
            } else {
                bad(*node, key, std::format("a number from {} to {}", min, max));
            }
        }
    }

    void size(std::string_view key, std::int32_t& out) {
        if (const toml::node* node = find(key)) {
            const auto value = node->value<std::int64_t>();
            if (value && *value >= kWindowMin && *value <= kWindowMax) {
                out = static_cast<std::int32_t>(*value);
            } else {
                bad(*node, key,
                    std::format("a whole number from {} to {}", kWindowMin, kWindowMax));
            }
        }
    }

    template <typename T, std::size_t N>
    void word(std::string_view key, const std::array<std::pair<const char*, T>, N>& words, T& out) {
        if (const toml::node* node = find(key)) {
            const auto value = node->value<std::string_view>();
            for (const auto& [text, meaning] : words) {
                if (value == text) {
                    out = meaning;
                    return;
                }
            }
            std::string choices;
            for (const auto& [text, meaning] : words) {
                choices += std::format("{}\"{}\"", choices.empty() ? "" : ", ", text);
            }
            bad(*node, key, "one of " + choices);
        }
    }

    [[nodiscard]] std::vector<std::string> take() { return std::move(problems_); }

private:
    // "a.b" looks into the table a.
    [[nodiscard]] const toml::node* find(std::string_view key) const {
        return root_.at_path(key).node();
    }

    void bad(const toml::node& node, std::string_view key, std::string_view what) {
        const toml::source_position where = node.source().begin;
        problems_.push_back(std::format("{}:{}:{}: '{}' must be {}; using the default", source_,
                                        where.line, where.column, key, what));
    }

    const toml::table& root_;
    std::string_view source_;
    std::vector<std::string> problems_;
};

// A TOML basic string: quotes, backslashes and control characters escaped. text must be UTF-8.
std::string toml_string(std::string_view text) {
    std::string out{"\""};
    for (const char c : text) {
        const auto byte = static_cast<unsigned char>(c);
        if (c == '"' || c == '\\') {
            out += '\\';
            out += c;
        } else if (byte < 0x20U || byte == 0x7FU) {
            out += std::format("\\u{:04X}", static_cast<unsigned>(byte));
        } else {
            out += c;
        }
    }
    out += '"';
    return out;
}

template <typename T, std::size_t N>
const char* word_of(const std::array<std::pair<const char*, T>, N>& words, T value) {
    for (const auto& [text, meaning] : words) {
        if (meaning == value) {
            return text;
        }
    }
    return words.front().first;
}

}  // namespace

std::filesystem::path default_state_path() {
    const char* xdg = std::getenv("XDG_STATE_HOME");  // NOLINT(concurrency-mt-unsafe)
    // The XDG base directory spec ignores relative paths.
    if (xdg != nullptr && xdg[0] == '/') {
        return std::filesystem::path{xdg} / "nordend" / "state.toml";
    }
    const char* home = std::getenv("HOME");  // NOLINT(concurrency-mt-unsafe)
    if (home != nullptr && home[0] != '\0') {
        return std::filesystem::path{home} / ".local" / "state" / "nordend" / "state.toml";
    }
    return {};
}

StateResult parse_state(std::string_view text, std::string_view source) {
    StateResult result;
    toml::table root;
    try {
        root = toml::parse(text, source);
    } catch (const toml::parse_error& e) {
        const toml::source_position where = e.source().begin;
        result.problems.push_back(std::format("{}:{}:{}: {}; using the defaults", source,
                                              where.line, where.column, e.description()));
        result.broken = true;
        return result;
    }
    State& s = result.state;
    Reader read{root, source};
    read.word("view.mode", kModes, s.mode);
    read.flag("view.show_hidden", s.show_hidden);
    read.word("view.list_size", kListSizeWords, s.list_size);
    read.flag("sidebar.visible", s.sidebar_visible);
    read.number("sidebar.width", kSidebarMin, kSidebarMax, s.sidebar_width);
    read.flag("info.visible", s.info_visible);
    read.number("info.width", kInfoMin, kInfoMax, s.info_width);
    read.flag("info.expanded", s.info_expanded);
    read.word("details.sort", kSortKeys, s.sort_key);
    read.flag("details.descending", s.sort_descending);
    read.clamped_number("details.size_width", kColumnMin, kColumnMax, s.details_widths[0]);
    read.clamped_number("details.modified_width", kColumnMin, kColumnMax, s.details_widths[1]);
    read.clamped_number("details.type_width", kColumnMin, kColumnMax, s.details_widths[2]);
    read.size("window.width", s.window_width);
    read.size("window.height", s.window_height);
    read.flag("window.maximized", s.maximized);
    result.problems = read.take();
    if (const toml::node* grid = root.at_path("view.grid_icon").node()) {
        const std::optional<std::int64_t> pixels = grid->value<std::int64_t>();
        if (pixels && std::ranges::find(kGridIconSizes, *pixels) != kGridIconSizes.end()) {
            s.grid_icon = static_cast<std::int32_t>(*pixels);
        } else {
            const toml::source_position where = grid->source().begin;
            result.problems.push_back(
                std::format("{}:{}:{}: 'view.grid_icon' must be one of {}; using the default",
                            source, where.line, where.column, grid_size_choices()));
        }
    }

    // [palette] recent: a list of ids; what is not a string is left out.
    if (const toml::node* recent = root.at_path("palette.recent").node()) {
        if (const toml::array* list = recent->as_array()) {
            for (const toml::node& id : *list) {
                const std::optional<std::string_view> value = id.value<std::string_view>();
                if (value && !value->empty() && s.palette_recent.size() < State::kMaxRecent) {
                    s.palette_recent.emplace_back(*value);
                }
            }
        } else {
            const toml::source_position where = recent->source().begin;
            result.problems.push_back(
                std::format("{}:{}:{}: 'palette.recent' must be a list of strings; left out",
                            source, where.line, where.column));
        }
    }

    // [trash] extra: top directories of non-mount-point trashes; non-absolute entries left out.
    if (const toml::node* extra = root.at_path("trash.extra").node()) {
        if (const toml::array* list = extra->as_array()) {
            for (const toml::node& item : *list) {
                const std::optional<std::string_view> value = item.value<std::string_view>();
                if (value && !value->empty() && value->front() == '/' &&
                    s.extra_trashes.size() < State::kMaxExtraTrashes) {
                    std::filesystem::path path{*value};
                    if (std::ranges::find(s.extra_trashes, path) == s.extra_trashes.end()) {
                        s.extra_trashes.push_back(std::move(path));
                    }
                }
            }
        } else {
            const toml::source_position where = extra->source().begin;
            result.problems.push_back(
                std::format("{}:{}:{}: 'trash.extra' must be a list of strings; left out", source,
                            where.line, where.column));
        }
    }

    // [sidebar] places_order ... drives_hidden: lists of names; what is not a string is left out.
    const auto names = [&](std::string_view key, std::vector<std::string>& out) {
        const toml::node* node = root.at_path(key).node();
        if (node == nullptr) {
            return;
        }
        const toml::array* list = node->as_array();
        if (list == nullptr) {
            const toml::source_position where = node->source().begin;
            result.problems.push_back(
                std::format("{}:{}:{}: '{}' must be a list of strings; left out", source,
                            where.line, where.column, key));
            return;
        }
        for (const toml::node& name : *list) {
            const std::optional<std::string_view> value = name.value<std::string_view>();
            if (value && !value->empty() && out.size() < State::kMaxSidebarNames &&
                std::ranges::find(out, *value) == out.end()) {
                out.emplace_back(*value);
            }
        }
    };
    names("sidebar.places_order", s.sidebar_menu.places_order);
    names("sidebar.places_hidden", s.sidebar_menu.places_hidden);
    names("sidebar.drives_order", s.sidebar_menu.drives_order);
    names("sidebar.drives_hidden", s.sidebar_menu.drives_hidden);
    // Drives' keys before 0.14.2, when the file system was a place: first in an old order.
    if (root.at_path("sidebar.drives_order").node() == nullptr) {
        names("sidebar.devices_order", s.sidebar_menu.drives_order);
        std::vector<std::string>& order = s.sidebar_menu.drives_order;
        if (!order.empty() && std::ranges::find(order, "filesystem") == order.end()) {
            order.insert(order.begin(), "filesystem");
        }
    }
    if (root.at_path("sidebar.drives_hidden").node() == nullptr) {
        names("sidebar.devices_hidden", s.sidebar_menu.drives_hidden);
    }
    s.sidebar_menu = fs::with_filesystem_in_drives(std::move(s.sidebar_menu), false);

    // [[tab]]: folder, mode, root (the columns'), shown. A tab that cannot be used is left out.
    if (const toml::node* tabs = root.get("tab")) {
        const auto problem = [&](const toml::node& node, std::string_view what) {
            const toml::source_position where = node.source().begin;
            result.problems.push_back(std::format("{}:{}:{}: {}; that tab is left out", source,
                                                  where.line, where.column, what));
        };
        const toml::array* list = tabs->as_array();
        if (list == nullptr) {
            problem(*tabs, "'tab' must be a list of tables ([[tab]])");
        } else {
            for (const toml::node& node : *list) {
                const toml::table* table = node.as_table();
                if (table == nullptr) {
                    problem(node, "a tab must be a table");
                    continue;
                }
                if (s.tabs.size() == State::kMaxTabs) {
                    problem(node, std::format("more than {} tabs", State::kMaxTabs));
                    break;
                }
                State::Tab tab;
                const std::optional<std::string_view> folder =
                    (*table)["folder"].value<std::string_view>();
                if (!folder || folder->empty() || folder->front() != '/') {
                    problem(node, "'folder' must be an absolute path");
                    continue;
                }
                tab.folder = std::filesystem::path{*folder};
                if (const toml::node* mode = table->get("mode")) {
                    const std::optional<std::string_view> word = mode->value<std::string_view>();
                    const auto* found = std::ranges::find_if(
                        kModes, [&](const auto& pair) { return word == pair.first; });
                    if (found == kModes.end()) {
                        problem(*mode, R"('mode' must be one of "columns", "grid", "details")");
                        continue;
                    }
                    tab.mode = found->second;
                }
                if (const toml::node* from = table->get("root")) {
                    const std::optional<std::string_view> given = from->value<std::string_view>();
                    if (!given || given->empty() || given->front() != '/') {
                        problem(*from, "'root' must be an absolute path");
                        continue;
                    }
                    tab.root = std::filesystem::path{*given};
                }
                if (const toml::node* name = table->get("cursor")) {
                    const std::optional<std::string_view> given = name->value<std::string_view>();
                    if (!given || given->find('/') != std::string_view::npos) {
                        problem(*name, "'cursor' must be a name in the folder");
                        continue;
                    }
                    tab.cursor = std::string{*given};
                }
                if (const toml::node* size = table->get("list_size")) {
                    const std::optional<std::string_view> word = size->value<std::string_view>();
                    const auto* found = std::ranges::find_if(
                        kListSizeWords, [&](const auto& pair) { return word == pair.first; });
                    if (found == kListSizeWords.end()) {
                        problem(
                            *size,
                            R"('list_size' must be one of "small", "usual", "large", "larger", "largest")");
                        continue;
                    }
                    tab.list_size = found->second;
                }
                if (const toml::node* grid = table->get("grid_icon")) {
                    const std::optional<std::int64_t> pixels = grid->value<std::int64_t>();
                    if (!pixels ||
                        std::ranges::find(kGridIconSizes, *pixels) == kGridIconSizes.end()) {
                        problem(*grid,
                                std::format("'grid_icon' must be one of {}", grid_size_choices()));
                        continue;
                    }
                    tab.grid_icon = static_cast<std::int32_t>(*pixels);
                }
                if (const toml::node* split_node = table->get("split_folder")) {
                    const auto split_problem = [&](const toml::node& bad_node,
                                                   std::string_view what) {
                        const toml::source_position where = bad_node.source().begin;
                        result.problems.push_back(
                            std::format("{}:{}:{}: {}; that tab's split is left out", source,
                                        where.line, where.column, what));
                    };
                    const std::optional<std::string_view> split_folder =
                        split_node->value<std::string_view>();
                    if (!split_folder || split_folder->empty() || split_folder->front() != '/') {
                        split_problem(*split_node, "'split_folder' must be an absolute path");
                    } else {
                        State::Tab::Split split;
                        split.folder = std::filesystem::path{*split_folder};
                        bool ok = true;
                        if (const toml::node* mode = table->get("split_mode")) {
                            const std::optional<std::string_view> word =
                                mode->value<std::string_view>();
                            const auto* found = std::ranges::find_if(
                                kModes, [&](const auto& pair) { return word == pair.first; });
                            if (found == kModes.end()) {
                                split_problem(
                                    *mode,
                                    R"('split_mode' must be one of "columns", "grid", "details")");
                                ok = false;
                            } else {
                                split.mode = found->second;
                            }
                        }
                        if (ok) {
                            if (const toml::node* from = table->get("split_root")) {
                                const std::optional<std::string_view> given =
                                    from->value<std::string_view>();
                                if (!given || given->empty() || given->front() != '/') {
                                    split_problem(*from, "'split_root' must be an absolute path");
                                    ok = false;
                                } else {
                                    split.root = std::filesystem::path{*given};
                                }
                            }
                        }
                        if (ok) {
                            if (const toml::node* name = table->get("split_cursor")) {
                                const std::optional<std::string_view> given =
                                    name->value<std::string_view>();
                                if (!given || given->find('/') != std::string_view::npos) {
                                    split_problem(*name,
                                                  "'split_cursor' must be a name in the folder");
                                    ok = false;
                                } else {
                                    split.cursor = std::string{*given};
                                }
                            }
                        }
                        if (ok) {
                            if (const toml::node* size = table->get("split_list_size")) {
                                const std::optional<std::string_view> word =
                                    size->value<std::string_view>();
                                const auto* found = std::ranges::find_if(
                                    kListSizeWords,
                                    [&](const auto& pair) { return word == pair.first; });
                                if (found == kListSizeWords.end()) {
                                    split_problem(
                                        *size,
                                        R"('split_list_size' must be one of "small", "usual", "large", "larger", "largest")");
                                    ok = false;
                                } else {
                                    split.list_size = found->second;
                                }
                            }
                        }
                        if (ok) {
                            if (const toml::node* grid = table->get("split_grid_icon")) {
                                const std::optional<std::int64_t> pixels =
                                    grid->value<std::int64_t>();
                                if (!pixels || std::ranges::find(kGridIconSizes, *pixels) ==
                                                   kGridIconSizes.end()) {
                                    split_problem(*grid,
                                                  std::format("'split_grid_icon' must be one of {}",
                                                              grid_size_choices()));
                                    ok = false;
                                } else {
                                    split.grid_icon = static_cast<std::int32_t>(*pixels);
                                }
                            }
                        }
                        if (ok) {
                            if (const toml::node* frac = table->get("split_fraction")) {
                                const std::optional<double> value = frac->value<double>();
                                const std::optional<float> parsed =
                                    value && *value >= 0.0 && *value <= 1.0
                                        ? std::optional<float>{static_cast<float>(*value)}
                                        : std::nullopt;
                                if (parsed && *parsed >= kSplitMin && *parsed <= kSplitMax) {
                                    tab.split_fraction = *parsed;
                                } else {
                                    split_problem(*frac,
                                                  std::format("'split_fraction' must be a number "
                                                              "from {} to {}",
                                                              kSplitMin, kSplitMax));
                                    ok = false;
                                }
                            }
                        }
                        if (ok) {
                            if (const toml::node* active_node = table->get("split_active")) {
                                if (const std::optional<bool> value = active_node->value<bool>()) {
                                    tab.split_active = *value;
                                } else {
                                    split_problem(*active_node,
                                                  "'split_active' must be true or false");
                                    ok = false;
                                }
                            }
                        }
                        if (ok) {
                            tab.split = std::move(split);
                        } else {
                            tab.split_fraction = 0.5F;
                            tab.split_active = false;
                        }
                    }
                }
                if ((*table)["shown"].value_or(false)) {
                    s.shown_tab = s.tabs.size();
                }
                s.tabs.push_back(std::move(tab));
            }
        }
    }

    // [[folder_view]]: folder, mode, sort, descending. One that cannot be used is left out.
    if (const toml::node* views = root.get("folder_view")) {
        const auto problem = [&](const toml::node& node, std::string_view what) {
            const toml::source_position where = node.source().begin;
            result.problems.push_back(std::format("{}:{}:{}: {}; that folder's view is left out",
                                                  source, where.line, where.column, what));
        };
        std::vector<State::FolderView> list;
        if (const toml::array* array = views->as_array(); array == nullptr) {
            problem(*views, "'folder_view' must be a list of tables ([[folder_view]])");
        } else {
            for (const toml::node& node : *array) {
                const toml::table* table = node.as_table();
                const std::optional<std::string_view> folder =
                    table != nullptr ? (*table)["folder"].value<std::string_view>() : std::nullopt;
                const std::optional<std::string_view> mode =
                    table != nullptr ? (*table)["mode"].value<std::string_view>() : std::nullopt;
                const std::optional<std::string_view> sort =
                    table != nullptr ? (*table)["sort"].value<std::string_view>() : std::nullopt;
                const auto* found_mode = std::ranges::find_if(
                    kModes, [&](const auto& pair) { return mode == pair.first; });
                const auto* found_sort = std::ranges::find_if(
                    kSortKeys, [&](const auto& pair) { return sort == pair.first; });
                const toml::node* descending =
                    table != nullptr ? table->get("descending") : nullptr;
                if (!folder || folder->empty() || folder->front() != '/' ||
                    found_mode == kModes.end() || found_sort == kSortKeys.end() ||
                    (descending != nullptr && !descending->is_boolean())) {
                    problem(node,
                            "a folder's view needs an absolute 'folder', a 'mode' and a 'sort', "
                            "and 'descending' true or false");
                    continue;
                }
                list.push_back(
                    {.folder = std::filesystem::path{*folder},
                     .mode = found_mode->second,
                     .sort_key = found_sort->second,
                     .sort_descending = descending != nullptr && descending->value_or(false)});
            }
        }
        s.folder_views = State::FolderViews{std::move(list)};
    }
    return result;
}

StateResult load_state(const std::filesystem::path& path) {
    const core::TextFile file = core::read_text_file(path);
    if (!file.exists) {
        StateResult result;
        result.missing = true;
        return result;
    }
    if (!file.error.empty()) {
        StateResult result;
        result.problems.push_back(std::format("{}: {}", path.string(), file.error));
        result.unreadable = true;
        return result;
    }
    return parse_state(file.text, path.string());
}

std::string format_state(const State& s) {
    const auto flag = [](bool value) { return value ? "true" : "false"; };
    std::string recent;
    for (std::size_t i = 0; i < s.palette_recent.size() && i < State::kMaxRecent; ++i) {
        if (core::valid_utf8(s.palette_recent[i])) {
            recent +=
                std::format("{}{}", recent.empty() ? "" : ", ", toml_string(s.palette_recent[i]));
        }
    }
    const auto names = [](const std::vector<std::string>& list) {
        std::string out;
        for (std::size_t i = 0; i < list.size() && i < State::kMaxSidebarNames; ++i) {
            if (core::valid_utf8(list[i])) {
                out += std::format("{}{}", out.empty() ? "" : ", ", toml_string(list[i]));
            }
        }
        return out;
    };
    std::string tabs;
    for (std::size_t i = 0; i < s.tabs.size(); ++i) {
        const State::Tab& tab = s.tabs[i];
        const std::string folder = tab.folder.string();
        const std::string root = tab.root.string();
        if (!core::valid_utf8(folder) || !core::valid_utf8(root) || !core::valid_utf8(tab.cursor)) {
            continue;  // TOML holds only UTF-8: a tab on such a name is not remembered
        }
        tabs += std::format("\n[[tab]]\nfolder = {}\nmode = \"{}\"\n", toml_string(folder),
                            word_of(kModes, tab.mode));
        if (!root.empty()) {
            tabs += std::format("root = {}\n", toml_string(root));
        }
        if (!tab.cursor.empty()) {
            tabs += std::format("cursor = {}\n", toml_string(tab.cursor));
        }
        if (tab.list_size && *tab.list_size < kListSizeWords.size()) {
            tabs += std::format("list_size = \"{}\"\n", word_of(kListSizeWords, *tab.list_size));
        }
        if (tab.grid_icon) {
            tabs += std::format("grid_icon = {}\n", *tab.grid_icon);
        }
        if (tab.split) {
            const std::string split_folder = tab.split->folder.string();
            const std::string split_root = tab.split->root.string();
            if (core::valid_utf8(split_folder) && core::valid_utf8(split_root) &&
                core::valid_utf8(tab.split->cursor)) {
                tabs += std::format("split_folder = {}\nsplit_mode = \"{}\"\n",
                                    toml_string(split_folder), word_of(kModes, tab.split->mode));
                if (!split_root.empty()) {
                    tabs += std::format("split_root = {}\n", toml_string(split_root));
                }
                if (!tab.split->cursor.empty()) {
                    tabs += std::format("split_cursor = {}\n", toml_string(tab.split->cursor));
                }
                if (tab.split->list_size && *tab.split->list_size < kListSizeWords.size()) {
                    tabs += std::format("split_list_size = \"{}\"\n",
                                        word_of(kListSizeWords, *tab.split->list_size));
                }
                if (tab.split->grid_icon) {
                    tabs += std::format("split_grid_icon = {}\n", *tab.split->grid_icon);
                }
                const float fraction = std::isfinite(tab.split_fraction)
                                           ? std::clamp(tab.split_fraction, kSplitMin, kSplitMax)
                                           : 0.5F;
                tabs += std::format("split_fraction = {}\n", fraction);
                if (tab.split_active) {
                    tabs += "split_active = true\n";
                }
            }
        }
        if (i == s.shown_tab) {
            tabs += "shown = true\n";
        }
    }
    std::string views;
    for (const State::FolderView& view : s.folder_views.list()) {
        const std::string folder = view.folder.string();
        if (!core::valid_utf8(folder)) {
            continue;
        }
        views += std::format("\n[[folder_view]]\nfolder = {}\nmode = \"{}\"\nsort = \"{}\"\n",
                             toml_string(folder), word_of(kModes, view.mode),
                             word_of(kSortKeys, view.sort_key));
        if (view.sort_descending) {
            views += "descending = true\n";
        }
    }
    std::string extra_trashes;
    for (std::size_t i = 0; i < s.extra_trashes.size() && i < State::kMaxExtraTrashes; ++i) {
        const std::string path = s.extra_trashes[i].string();
        if (!path.empty() && path.front() == '/' && core::valid_utf8(path)) {
            extra_trashes +=
                std::format("{}{}", extra_trashes.empty() ? "" : ", ", toml_string(path));
        }
    }
    return std::format(
               "# How Nordend was left, read at start. Written by Nordend: no need to edit it.\n"
               "\n"
               "[view]\n"
               "mode = \"{}\"\n"
               "show_hidden = {}\n"
               "list_size = \"{}\"\n"
               "grid_icon = {}\n"
               "\n"
               "[sidebar]\n"
               "visible = {}\n"
               "width = {}\n"
               "places_order = [{}]\n"
               "places_hidden = [{}]\n"
               "drives_order = [{}]\n"
               "drives_hidden = [{}]\n"
               "\n"
               "[info]\n"
               "visible = {}\n"
               "width = {}\n"
               "expanded = {}\n"
               "\n"
               "[details]\n"
               "sort = \"{}\"\n"
               "descending = {}\n"
               "size_width = {}\n"
               "modified_width = {}\n"
               "type_width = {}\n"
               "\n"
               "[window]\n"
               "width = {}\n"
               "height = {}\n"
               "maximized = {}\n"
               "\n"
               "[palette]\n"
               "recent = [{}]\n"
               "\n"
               "[trash]\n"
               "extra = [{}]\n",
               word_of(kModes, s.mode), flag(s.show_hidden), word_of(kListSizeWords, s.list_size),
               s.grid_icon, flag(s.sidebar_visible), s.sidebar_width,
               names(s.sidebar_menu.places_order), names(s.sidebar_menu.places_hidden),
               names(s.sidebar_menu.drives_order), names(s.sidebar_menu.drives_hidden),
               flag(s.info_visible), s.info_width, flag(s.info_expanded),
               word_of(kSortKeys, s.sort_key), flag(s.sort_descending), s.details_widths[0],
               s.details_widths[1], s.details_widths[2], s.window_width, s.window_height,
               flag(s.maximized), recent, extra_trashes) +
           tabs + views;
}

State::FolderViews::FolderViews(std::vector<FolderView> list) {
    // The last of each folder's, the newest kMax, oldest first.
    std::vector<FolderView> kept;
    std::unordered_set<std::string> seen;
    for (auto view = list.rbegin(); view != list.rend() && kept.size() < kMax; ++view) {
        if (seen.insert(view->folder.native()).second) {
            kept.push_back(std::move(*view));
        }
    }
    std::ranges::reverse(kept);
    list_ = std::make_shared<const std::vector<FolderView>>(std::move(kept));
}

const std::vector<State::FolderView>& State::FolderViews::list() const noexcept {
    static const std::vector<FolderView> kNone;
    return list_ ? *list_ : kNone;
}

const State::FolderView* State::FolderViews::find(const std::filesystem::path& folder) const {
    const std::vector<FolderView>& all = list();
    const auto found = std::ranges::find_if(
        all, [&](const FolderView& view) { return view.folder.native() == folder.native(); });
    return found == all.end() ? nullptr : &*found;
}

State::FolderViews State::FolderViews::with(FolderView view) const {
    std::vector<FolderView> next;
    next.reserve(std::min(list().size() + 1, kMax));
    const bool full = list().size() >= kMax && find(view.folder) == nullptr;
    for (const FolderView& each : list() | std::views::drop(full ? 1 : 0)) {
        if (each.folder.native() != view.folder.native()) {
            next.push_back(each);
        }
    }
    next.push_back(std::move(view));
    FolderViews out;
    out.list_ = std::make_shared<const std::vector<FolderView>>(std::move(next));
    return out;
}

State::FolderViews State::FolderViews::without(const std::filesystem::path& folder) const {
    if (find(folder) == nullptr) {
        return *this;
    }
    std::vector<FolderView> next;
    std::ranges::copy_if(list(), std::back_inserter(next), [&](const FolderView& view) {
        return view.folder.native() != folder.native();
    });
    FolderViews out;
    out.list_ = std::make_shared<const std::vector<FolderView>>(std::move(next));
    return out;
}

namespace {

// Each of fields from mine when mine changed any of them since base.
template <class... Fields>
void take(State& out, const State& base, const State& mine, Fields State::*... fields) {
    if (((mine.*fields != base.*fields) || ...)) {
        ((out.*fields = mine.*fields), ...);
    }
}

// An exclusive flock on a folder while alive, waited for two seconds at most; error() says why
// there is none (a file system without flock, another Nordend stopped while it held it).
class FolderLock {
public:
    explicit FolderLock(const std::filesystem::path& folder)
        : fd_{::open(folder.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC)} {
        if (fd_ < 0) {
            error_ = {errno, std::generic_category()};
            return;
        }
        for (int tries = 0; ::flock(fd_, LOCK_EX | LOCK_NB) != 0; ++tries) {
            if ((errno != EWOULDBLOCK && errno != EINTR) || tries == 200) {
                error_ = errno == EWOULDBLOCK ? std::make_error_code(std::errc::timed_out)
                                              : std::error_code{errno, std::generic_category()};
                ::close(fd_);
                fd_ = -1;
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{10});
        }
    }

    ~FolderLock() {
        if (fd_ >= 0) {
            ::close(fd_);  // and the lock with it
        }
    }

    FolderLock(const FolderLock&) = delete;
    FolderLock& operator=(const FolderLock&) = delete;
    FolderLock(FolderLock&&) = delete;
    FolderLock& operator=(FolderLock&&) = delete;

    [[nodiscard]] const std::error_code& error() const noexcept { return error_; }

private:
    int fd_;
    std::error_code error_;
};

}  // namespace

std::vector<std::filesystem::path> merge_extra_trashes(
    std::span<const std::filesystem::path> first, std::span<const std::filesystem::path> second) {
    std::vector<std::filesystem::path> merged;
    merged.reserve(std::min(first.size() + second.size(), State::kMaxExtraTrashes));
    const auto append = [&](std::span<const std::filesystem::path> paths) {
        for (const std::filesystem::path& path : paths) {
            if (merged.size() >= State::kMaxExtraTrashes) {
                return;
            }
            if (path.is_absolute() && std::ranges::find(merged, path) == merged.end()) {
                merged.push_back(path);
            }
        }
    };
    append(first);
    append(second);
    return merged;
}

State merged_state(const State& base, const State& mine, const State& theirs) {
    State out = theirs;
    take(out, base, mine, &State::mode);
    take(out, base, mine, &State::show_hidden);
    take(out, base, mine, &State::sidebar_visible);
    take(out, base, mine, &State::sidebar_width);
    take(out, base, mine, &State::info_visible);
    take(out, base, mine, &State::info_width);
    take(out, base, mine, &State::info_expanded);
    take(out, base, mine, &State::sort_key, &State::sort_descending);
    take(out, base, mine, &State::details_widths);
    take(out, base, mine, &State::list_size);
    take(out, base, mine, &State::grid_icon);
    take(out, base, mine, &State::window_width, &State::window_height, &State::maximized);
    take(out, base, mine, &State::tabs, &State::shown_tab);
    take(out, base, mine, &State::palette_recent);
    take(out, base, mine, &State::sidebar_menu);
    if (mine.extra_trashes != base.extra_trashes) {
        out.extra_trashes = merge_extra_trashes(theirs.extra_trashes, mine.extra_trashes);
    }
    // Folder by folder: what this window set or forgot since base, over theirs.
    if (mine.folder_views != base.folder_views) {
        State::FolderViews views = theirs.folder_views;
        for (const State::FolderView& view : mine.folder_views.list()) {
            const State::FolderView* before = base.folder_views.find(view.folder);
            if (before == nullptr || *before != view) {
                views = views.with(view);
            }
        }
        // Gone from a full list may be only the oldest making room, not forgotten.
        if (mine.folder_views.list().size() < State::FolderViews::kMax) {
            for (const State::FolderView& view : base.folder_views.list()) {
                if (mine.folder_views.find(view.folder) == nullptr) {
                    views = views.without(view.folder);
                }
            }
        }
        out.folder_views = std::move(views);
    }
    return out;
}

// Writes in generation order: one older than the last written is dropped.
struct StateKeeper::File {
    std::filesystem::path path;
    std::mutex mutex;
    std::uint64_t written{0};
    State base;  // what this window wrote last, or found at start

    bool told_lock{false};

    // An error, or the problems of the file found there; empty when all went well.
    std::string write(std::uint64_t generation, const State& mine, bool& failed) {
        const std::scoped_lock lock{mutex};
        failed = false;
        if (generation <= written) {
            return {};
        }
        written = generation;
        // The folder first: another Nordend's read and write wait on its lock.
        if (const std::error_code error = core::make_private_folders(path.parent_path())) {
            failed = true;
            return error.message();
        }
        const FolderLock others{path.parent_path()};
        std::vector<std::string> said;
        if (others.error() && !told_lock) {
            told_lock = true;
            said.push_back(std::format("no lock on the folder ({}): written without it",
                                       others.error().message()));
        }
        const StateResult there = load_state(path);
        said.insert(said.end(), there.problems.begin(), there.problems.end());
        const auto joined = [&said] {
            std::string text;
            for (const std::string& line : said) {
                text += text.empty() ? line : "; " + line;
            }
            return text;
        };
        if (there.unreadable) {
            failed = true;  // what another window wrote may be there: tried again later
            return joined();
        }
        // Nothing there to keep: this window's whole state goes in.
        const State state =
            merged_state(base, mine, there.missing || there.broken ? mine : there.state);
        // Where the user has been: theirs alone, even when an older Nordend made it readable.
        if (const std::error_code error = core::write_file_atomically(
                path, format_state(state),
                {.mode = 0600, .private_file = true, .through_links = true})) {
            failed = true;  // base stays: the change is written with the next one
            said.push_back(error.message());
            return joined();
        }
        base = mine;
        return joined();
    }

    void forget_tabs() {
        const std::scoped_lock lock{mutex};
        base.tabs.clear();
        base.shown_tab = 0;
    }
};

StateKeeper::StateKeeper(core::EventLoop& loop, core::WorkerPool& pool, std::filesystem::path path,
                         State saved, std::chrono::milliseconds delay)
    : loop_{loop},
      pool_{pool},
      path_{std::move(path)},
      delay_{delay},
      saved_{saved},
      current_{std::move(saved)},
      file_{std::make_shared<File>()} {
    file_->path = path_;
    file_->base = saved_;
}

StateKeeper::~StateKeeper() { loop_.remove(timer_); }

void StateKeeper::note(const State& state) {
    if (state == current_) {
        return;
    }
    current_ = state;
    ++generation_;
    if (path_.empty() || writing_) {
        return;  // a write in flight checks again when it ends
    }
    loop_.remove(timer_);
    timer_ = loop_.add_timer(delay_, std::chrono::milliseconds{0}, [this] {
        timer_ = 0;
        write();
    });
}

void StateKeeper::write() {
    if ((current_ == saved_ && !retry_) || path_.empty()) {
        return;
    }
    if (retry_) {
        ++generation_;  // the failed one counts as written
    }
    saved_ = current_;
    writing_ = true;
    pool_.submit(
        core::Priority::prefetch,
        [file = file_, generation = generation_,
         mine = current_](const core::CancelToken& /*token*/) {
            bool failed = false;
            std::string said = file->write(generation, mine, failed);
            return std::pair{failed, std::move(said)};
        },
        [this](const std::pair<bool, std::string>& done) {
            writing_ = false;
            retry_ = done.first;
            if (!done.second.empty() && done.second != told_) {
                log::warn("state: {}: {}", path_.string(), done.second);
            }
            told_ = done.second;
            if (!retry_) {
                write();  // what changed meanwhile
                return;
            }
            loop_.remove(timer_);
            timer_ = loop_.add_timer(kRetry, std::chrono::milliseconds{0}, [this] {
                timer_ = 0;
                write();
            });
        });
}

void StateKeeper::flush() {
    loop_.remove(timer_);
    timer_ = 0;
    if ((current_ == saved_ && !retry_) || path_.empty()) {
        return;
    }
    saved_ = current_;
    ++generation_;  // after any write in flight, a failed one too
    if (const std::string said = file_->write(generation_, saved_, retry_); !said.empty()) {
        log::warn("state: {}: {}", path_.string(), said);
    }
}

void StateKeeper::opened_without_tabs() { file_->forget_tabs(); }

bool is_restorable_folder(const std::filesystem::path& folder) {
    return !folder.empty() && !fs::is_trash(folder) && !fs::is_search(folder);
}

bool columns_unfold_from_root(State::Mode mode, const std::filesystem::path& folder,
                              const std::filesystem::path& root) {
    if (mode != State::Mode::columns || root.empty() || fs::is_search(folder)) {
        return false;
    }
    const std::filesystem::path relative = folder.lexically_relative(root);
    return !relative.empty() && *relative.begin() != "..";
}

RestoredTabs restorable_tabs(std::span<const State::Tab> tabs, std::size_t shown) {
    RestoredTabs out;
    out.tabs.reserve(tabs.size());
    for (std::size_t i = 0; i < tabs.size(); ++i) {
        if (!is_restorable_folder(tabs[i].folder)) {
            continue;
        }
        if (i == shown) {
            out.shown = out.tabs.size();
        }
        out.tabs.push_back(&tabs[i]);
    }
    return out;
}

StartupPreload plan_startup_preload(const std::filesystem::path& start_dir, const State& state,
                                    bool per_folder, const fs::MimeDatabase* mime,
                                    const std::filesystem::path& cwd,
                                    const std::filesystem::path& home, std::string_view mountinfo) {
    std::filesystem::path raw;
    std::filesystem::path view_folder;
    bool from_saved_tab = false;
    if (!start_dir.empty()) {
        if (start_dir.native().contains("://") || fs::is_trash(start_dir) ||
            fs::is_search(start_dir)) {
            return {};
        }
        if (start_dir.is_absolute()) {
            raw = start_dir;
        } else {
            if (cwd.empty() || !cwd.is_absolute()) {
                return {};
            }
            raw = cwd / start_dir;
        }
    } else if (const RestoredTabs restored = restorable_tabs(state.tabs, state.shown_tab);
               !restored.tabs.empty()) {
        from_saved_tab = true;
        const State::Tab& tab = *restored.tabs[restored.shown];
        const bool use_split =
            tab.split && tab.split_active && is_restorable_folder(tab.split->folder);
        const std::filesystem::path& folder = use_split ? tab.split->folder : tab.folder;
        const std::filesystem::path& root = use_split ? tab.split->root : tab.root;
        State::Mode mode = use_split ? tab.split->mode : tab.mode;
        if (per_folder) {
            if (const State::FolderView* fv = state.folder_views.find(folder)) {
                mode = fv->mode;
            }
        }
        view_folder = folder;
        raw = columns_unfold_from_root(mode, folder, root) ? root : folder;
    } else {
        raw = home.empty() ? std::filesystem::path{"/"} : home;
    }

    std::filesystem::path target;
    if (from_saved_tab) {
        if (!fs::is_fast_local_path(mountinfo, raw)) {
            return {};
        }
        // Browser::restore_tabs opens saved tab paths verbatim without touching disk up front.
        target = std::move(raw);
    } else {
        target = fs::resolve_fast_local_path(mountinfo, raw);
        if (target.empty()) {
            return {};
        }
    }
    fs::SortOrder order{.key = state.sort_key,
                        .descending = state.sort_descending,
                        .directories_first = true,
                        .mime = mime};
    if (per_folder) {
        const std::filesystem::path& key = view_folder.empty() ? target : view_folder;
        if (const State::FolderView* fv = state.folder_views.find(key)) {
            order.key = fv->sort_key;
            order.descending = fv->sort_descending;
        }
    }
    return {.directory = std::move(target), .order = order};
}

}  // namespace nordend::views
