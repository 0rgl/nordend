#include "nordend/core/config.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <format>
#include <functional>
#include <initializer_list>
#include <iterator>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <toml++/toml.hpp>
#include <utility>
#include <vector>

#include "nordend/core/command_line.hpp"
#include "nordend/core/file.hpp"
#include "nordend/core/utf8.hpp"

namespace nordend::core {
namespace {

const char* type_name(const toml::node& node) {
    switch (node.type()) {
        case toml::node_type::string:
            return "a string";
        case toml::node_type::integer:
            return "an integer";
        case toml::node_type::floating_point:
            return "a number with decimals";
        case toml::node_type::boolean:
            return "a boolean";
        case toml::node_type::date:
            return "a date";
        case toml::node_type::time:
            return "a time";
        case toml::node_type::date_time:
            return "a date-time";
        case toml::node_type::array:
            return "an array";
        case toml::node_type::table:
            return "a table";
        case toml::node_type::none:
            break;
    }
    return "nothing";
}

// Walks the parsed document, filling the config and collecting problems.
std::string lower_case(std::string_view text) {
    std::string out{text};
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return out;
}

bool has_control_char(std::string_view text) noexcept {
    return std::ranges::any_of(text, [](char c) {
        const auto byte = static_cast<unsigned char>(c);
        return byte < 0x20U || byte == 0x7FU;
    });
}

constexpr std::size_t kMaxSettingsOverlayBytes = std::size_t{1024} * 1024;

class Reader {
public:
    // A key inside a section and how to read its value.
    struct Field {
        std::string_view name;
        std::function<void(const toml::node& node, const std::string& path)> read;
    };

    explicit Reader(std::string_view source, bool overlay = false)
        : source_{source}, overlay_{overlay} {}

    [[nodiscard]] bool overlay() const noexcept { return overlay_; }

    void report(const toml::source_region& where, std::string_view what) {
        problems_.push_back({where.begin, std::format("{}:{}:{}: {}", source_, where.begin.line,
                                                      where.begin.column, what)});
    }

    [[nodiscard]] std::size_t problem_count() const noexcept { return problems_.size(); }

    // A problem said right after the last of those reported since problem_count() was since.
    void report_after(std::size_t since, std::string_view what) {
        toml::source_position where{};
        for (std::size_t i = since; i < problems_.size(); ++i) {
            if (std::pair{problems_[i].where.line, problems_[i].where.column} >=
                std::pair{where.line, where.column}) {
                where = problems_[i].where;
            }
        }
        problems_.push_back(
            {where, std::format("{}:{}:{}: {}", source_, where.line, where.column, what)});
    }

    // Problems in file order (toml++ tables iterate by key, not by position).
    [[nodiscard]] std::vector<std::string> take_problems() {
        std::ranges::stable_sort(problems_, [](const Problem& a, const Problem& b) {
            return std::pair{a.where.line, a.where.column} <
                   std::pair{b.where.line, b.where.column};
        });
        std::vector<std::string> out;
        out.reserve(problems_.size());
        for (Problem& problem : problems_) {
            out.push_back(std::move(problem.text));
        }
        problems_.clear();
        return out;
    }

    void read_section(const toml::node& node, std::string_view section,
                      std::initializer_list<Field> fields) {
        const toml::table* table = node.as_table();
        if (table == nullptr) {
            report(node.source(), std::format("'{}' must be a section ([{}]), got {}; ignored",
                                              section, section, type_name(node)));
            return;
        }
        for (const auto& [key, value] : *table) {
            const std::string path = std::format("{}.{}", section, key.str());
            if (overlay_) {
                if (const ConfigKey* meta = find_config_key(section, key.str());
                    meta != nullptr && !meta->scalar) {
                    report(key.source(),
                           std::format("'{}' is only allowed in config.toml; ignored", path));
                    continue;
                }
            }
            bool known = false;
            for (const Field& field : fields) {
                if (key.str() == field.name) {
                    field.read(value, path);
                    known = true;
                    break;
                }
            }
            if (!known) {
                report(key.source(), std::format("unknown key '{}'; ignored", path));
            }
        }
    }

    // "#rrggbb", either case.
    void read_hex(const toml::node& node, const std::string& path, const ConfigKey& key,
                  std::optional<std::uint32_t>& out, bool* updated = nullptr) {
        const std::string kept =
            out ? std::format("\"#{:06x}\"", *out) : std::string{"the theme's"};
        const auto* value = node.as_string();
        if (value == nullptr) {
            report(node.source(), std::format("'{}' must be a colour \"#rrggbb\", got {}; using {}",
                                              path, type_name(node), kept));
            return;
        }
        const std::string_view text = value->get();
        std::uint32_t rgb = 0;
        if (key.parse_color(text, rgb)) {
            out = rgb;
            if (updated != nullptr) {
                *updated = true;
            }
            return;
        }
        report(node.source(),
               std::format(R"('{}': "{}" is not a colour "#rrggbb"; using {})", path, text, kept));
    }

    void read_string(const toml::node& node, const std::string& path, std::string& out) {
        const auto* value = node.as_string();
        if (value == nullptr) {
            report(node.source(), std::format("'{}' must be a string, got {}; using \"{}\"", path,
                                              type_name(node), out));
            return;
        }
        if (value->get().empty()) {
            report(node.source(), std::format("'{}' must not be empty; using \"{}\"", path, out));
            return;
        }
        out = value->get();
    }

    void read_string(const toml::node& node, const std::string& path, const ConfigKey& key,
                     std::string& out) {
        const auto* value = node.as_string();
        if (value == nullptr) {
            report(node.source(), std::format("'{}' must be a string, got {}; using \"{}\"", path,
                                              type_name(node), out));
            return;
        }
        if (!key.accepts_string(value->get())) {
            report(node.source(), std::format("'{}' must not be empty; using \"{}\"", path, out));
            return;
        }
        if (overlay_ && (!valid_utf8(value->get()) || has_control_char(value->get()))) {
            report(
                node.source(),
                std::format("'{}' must not contain control characters; using \"{}\"", path, out));
            return;
        }
        out = value->get();
    }

    // A list of strings; anything else keeps out.
    void read_strings(const toml::node& node, const std::string& path,
                      std::vector<std::string>& out) {
        const toml::array* array = node.as_array();
        if (array == nullptr) {
            report(node.source(), std::format("'{}' must be a list of strings, got {}; ignored",
                                              path, type_name(node)));
            return;
        }
        std::vector<std::string> strings;
        for (const toml::node& item : *array) {
            const auto* value = item.as_string();
            if (value == nullptr) {
                report(item.source(),
                       std::format("'{}' must be a list of strings, got {} in it; ignored", path,
                                   type_name(item)));
                return;
            }
            strings.push_back(value->get());
        }
        out = std::move(strings);
    }

    // A list of names: a bad one is reported and left out, the others kept. With allowed, a
    // name must be one of them, in any case, and is kept in lower case.
    void read_names(const toml::node& node, const std::string& path,
                    std::span<const std::string_view> allowed, std::vector<std::string>& out) {
        const toml::array* array = node.as_array();
        if (array == nullptr) {
            report(node.source(), std::format("'{}' must be a list of strings, got {}; ignored",
                                              path, type_name(node)));
            return;
        }
        std::vector<std::string> names;
        for (const toml::node& item : *array) {
            const auto* value = item.as_string();
            if (value == nullptr) {
                report(item.source(), std::format("'{}' must hold strings, got {}; ignored", path,
                                                  type_name(item)));
                continue;
            }
            std::string name = value->get();
            if (name.empty()) {
                report(item.source(),
                       std::format("'{}' must not hold an empty name; ignored", path));
                continue;
            }
            if (!allowed.empty()) {
                name = lower_case(name);
                if (std::ranges::find(allowed, name) == allowed.end()) {
                    std::string names_known;
                    for (const std::string_view known : allowed) {
                        names_known += std::format("{}{}", names_known.empty() ? "" : ", ", known);
                    }
                    report(item.source(), std::format("unknown place '{}' in '{}'; ignored ({})",
                                                      value->get(), path, names_known));
                    continue;
                }
            }
            names.push_back(std::move(name));
        }
        out = std::move(names);
    }

    void read_bool(const toml::node& node, const std::string& path, bool& out) {
        const auto* value = node.as_boolean();
        if (value == nullptr) {
            report(node.source(), std::format("'{}' must be true or false, got {}; using {}", path,
                                              type_name(node), out));
            return;
        }
        out = value->get();
    }

    void read_enum(const toml::node& node, const std::string& path, const ConfigKey& key,
                   std::size_t& out) {
        const std::string_view current =
            out < key.enum_values.size() ? key.enum_value(out) : key.default_string;
        std::string choice{current};
        read_string(node, path, choice);
        if (const std::size_t index = key.enum_index(choice); index != std::string_view::npos) {
            out = index;
            return;
        }
        std::string choices;
        std::size_t i = 0;
        for (const std::string_view allowed : key.enum_values) {
            if (i > 0) {
                choices += (i + 1 == key.enum_values.size()) ? " or " : ", ";
            }
            choices += std::format("\"{}\"", allowed);
            ++i;
        }
        report(node.source(), std::format("'{}' must be {}; using \"{}\"", path, choices, current));
    }

    void read_opacity(const toml::node& node, const std::string& path, const ConfigKey& key,
                      float& out) {
        const auto value = node.value<double>();
        if (!value || !std::isfinite(*value) || !key.accepts_float(*value)) {
            report(node.source(),
                   std::format("'{}' must be a number between {:g} and {:g}; using {}", path,
                               key.float_min, key.float_max, out));
            return;
        }
        out = static_cast<float>(*value);
    }

    // An integer or a decimal number between the key's bounds.
    void read_number(const toml::node& node, const std::string& path, const ConfigKey& key,
                     float& out) {
        const auto value = node.value<double>();
        if (!value || !std::isfinite(*value)) {
            report(node.source(), std::format("'{}' must be a number, got {}; using {:g}", path,
                                              type_name(node), out));
            return;
        }
        if (!key.accepts_float(*value)) {
            report(node.source(),
                   std::format("'{}' must be between {:g} and {:g}, got {:g}; using {:g}", path,
                               key.float_min, key.float_max, *value, out));
            return;
        }
        out = static_cast<float>(*value);
    }

    void read_int(const toml::node& node, const std::string& path, int min, int max, int& out) {
        const auto* value = node.as_integer();
        if (value == nullptr) {
            report(node.source(), std::format("'{}' must be an integer, got {}; using {}", path,
                                              type_name(node), out));
            return;
        }
        const std::int64_t number = value->get();
        if (number < min || number > max) {
            report(node.source(), std::format("'{}' must be between {} and {}, got {}; using {}",
                                              path, min, max, number, out));
            return;
        }
        out = static_cast<int>(number);
    }

    void read_int(const toml::node& node, const std::string& path, const ConfigKey& key, int& out) {
        read_int(node, path, key.int_min, key.int_max, out);
    }

private:
    struct Problem {
        toml::source_position where;
        std::string text;
    };

    std::string_view source_;
    bool overlay_{false};
    std::vector<Problem> problems_;
};

// The field codes an action's command may hold.
constexpr std::string_view kActionCodes{"fFuUd%"};

// An action's command line: a string split as an Exec value, or an array of words.
void read_action_exec(const toml::node& node, const std::string& path, Reader& reader,
                      Config::Action& action) {
    if (const auto* line = node.as_string()) {
        const std::optional<std::vector<std::string>> words = split_command_line(line->get());
        if (!words) {
            reader.report(node.source(),
                          std::format("'{}' cannot be split into words (a quote not closed, or "
                                      "nothing in it)",
                                      path));
            return;
        }
        // Every code inside a word is one: each must be known, and the paths come one way.
        bool list = false;
        bool one = false;
        for (const std::string& word : *words) {
            for (std::size_t i = 0; i < word.size(); ++i) {
                if (word[i] != '%') {
                    continue;
                }
                const char code = i + 1 < word.size() ? word[i + 1] : '\0';
                if (kActionCodes.find(code) == std::string_view::npos || code == '\0') {
                    reader.report(
                        node.source(),
                        std::format("'{}' has an unknown field code '%{}' (known: %f "
                                    "%F %u %U %d %%)",
                                    path, code == '\0' ? std::string{} : std::string{code}));
                    return;
                }
                list = list || code == 'F' || code == 'U';
                one = one || code == 'f' || code == 'u';
                ++i;
            }
        }
        if (list && one) {
            reader.report(node.source(),
                          std::format("'{}' takes the paths both as a list (%F %U) and one at a "
                                      "time (%f %u): choose one",
                                      path));
            return;
        }
        action.exec = *words;
        action.exec_words = false;
        return;
    }
    const toml::array* array = node.as_array();
    if (array == nullptr) {
        reader.report(node.source(), std::format("'{}' must be a string or a list of strings, "
                                                 "got {}",
                                                 path, type_name(node)));
        return;
    }
    std::vector<std::string> words;
    bool list = false;
    bool one = false;
    for (const toml::node& item : *array) {
        const auto* word = item.as_string();
        if (word == nullptr) {
            reader.report(item.source(), std::format("'{}' must be a list of strings, got {} in it",
                                                     path, type_name(item)));
            return;
        }
        const std::string& text = word->get();
        if (text.size() == 2 && text[0] == '%') {  // only a whole word is a code
            if (kActionCodes.find(text[1]) == std::string_view::npos) {
                reader.report(item.source(),
                              std::format("'{}' has an unknown field code '{}' (known: %f %F %u "
                                          "%U %d %%)",
                                          path, text));
                return;
            }
            list = list || text[1] == 'F' || text[1] == 'U';
            one = one || text[1] == 'f' || text[1] == 'u';
        }
        words.push_back(text);
    }
    if (words.empty() || words.front().empty()) {
        reader.report(node.source(), std::format("'{}' must start with a program", path));
        return;
    }
    if (list && one) {
        reader.report(node.source(),
                      std::format("'{}' takes the paths both as a list (%F %U) and one at a time "
                                  "(%f %u): choose one",
                                  path));
        return;
    }
    action.exec = std::move(words);
    action.exec_words = true;
}

// One [[action]] table; false when it has a problem (it is then left out: a filter misspelt must
// not offer a command for files it was not meant for).
bool read_action(const toml::node& node, std::size_t number, Reader& reader, Config& config) {
    const std::string section = std::format("action[{}]", number);
    const std::size_t before = reader.problem_count();
    Config::Action action;
    bool named = false;
    bool has_exec = false;
    reader.read_section(
        node, section,
        {{"name",
          [&](const toml::node& value, const std::string& path) {
              named = true;
              reader.read_string(value, path, action.name);
          }},
         {"exec",
          [&](const toml::node& value, const std::string& path) {
              has_exec = true;
              read_action_exec(value, path, reader, action);
          }},
         {"kinds",
          [&](const toml::node& value, const std::string& path) {
              std::vector<std::string> kinds;
              reader.read_strings(value, path, kinds);
              if (reader.problem_count() > before) {
                  return;
              }
              if (kinds.empty()) {
                  reader.report(value.source(),
                                std::format(R"('{}' must name "file", "folder" or both)", path));
                  return;
              }
              action.files = false;
              action.folders = false;
              for (const std::string& kind : kinds) {
                  if (kind == "file") {
                      action.files = true;
                  } else if (kind == "folder") {
                      action.folders = true;
                  } else {
                      reader.report(
                          value.source(),
                          std::format(R"('{}' takes "file" and "folder", got "{}")", path, kind));
                  }
              }
          }},
         {"patterns",
          [&](const toml::node& value, const std::string& path) {
              reader.read_strings(value, path, action.patterns);
          }},
         {"mime",
          [&](const toml::node& value, const std::string& path) {
              reader.read_strings(value, path, action.mime);
              for (const std::string& type : action.mime) {
                  if (type.find('*') != std::string::npos) {
                      reader.report(value.source(),
                                    std::format("'{}': wildcards (\"{}\") are not supported; "
                                                "name the types",
                                                path, type));
                  } else if (type.find('/') == std::string::npos) {
                      reader.report(
                          value.source(),
                          std::format(R"('{}': "{}" is not a type ("image/png"))", path, type));
                  }
              }
          }},
         {"min",
          [&](const toml::node& value, const std::string& path) {
              reader.read_int(value, path, 1, 1'000'000, action.min);
          }},
         {"max",
          [&](const toml::node& value, const std::string& path) {
              reader.read_int(value, path, 1, 1'000'000, action.max);
          }},
         {"background",
          [&](const toml::node& value, const std::string& path) {
              reader.read_bool(value, path, action.background);
          }},
         {"submenu",
          [&](const toml::node& value, const std::string& path) {
              reader.read_string(value, path, action.submenu);
          }},
         {"terminal", [&](const toml::node& value, const std::string& path) {
              reader.read_bool(value, path, action.terminal);
          }}});
    if (node.is_table()) {
        if (!named) {
            reader.report(node.source(), std::format("'{}' needs a name", section));
        }
        if (!has_exec) {
            reader.report(node.source(), std::format("'{}' needs an exec", section));
        }
        if (action.max != 0 && action.max < action.min) {
            reader.report(node.source(), std::format("'{}': max ({}) is less than min ({})",
                                                     section, action.max, action.min));
        }
    }
    if (reader.problem_count() > before) {
        // Said after what is wrong in it.
        reader.report_after(
            before, std::format("'{}'{} is left out", section,
                                action.name.empty() ? "" : std::format(" (\"{}\")", action.name)));
        return false;
    }
    config.actions.push_back(std::move(action));
    return true;
}

// A name in both [sidebar] <kind>_order and <kind>_hidden stays visible: said where the order
// has it. Places in any case, drives too (a UUID is the same in either), but a mount point as
// written.
void report_both(Reader& reader, const toml::node& sidebar, std::string_view kind) {
    const toml::table* table = sidebar.as_table();
    if (table == nullptr) {
        return;
    }
    const std::string order_key = std::format("{}_order", kind);
    const std::string hidden_key = std::format("{}_hidden", kind);
    const toml::array* order = table->get_as<toml::array>(order_key);
    const toml::array* hidden = table->get_as<toml::array>(hidden_key);
    if (order == nullptr || hidden == nullptr) {
        return;
    }
    const auto same = [](std::string_view a, std::string_view b) {
        return a.starts_with('/') ? a == b : lower_case(a) == lower_case(b);
    };
    for (const toml::node& item : *order) {
        const auto* name = item.as_string();
        if (name == nullptr || name->get().empty()) {
            continue;
        }
        const bool both = std::ranges::any_of(*hidden, [&](const toml::node& other) {
            const auto* hidden_name = other.as_string();
            return hidden_name != nullptr && same(name->get(), hidden_name->get());
        });
        if (both) {
            reader.report(item.source(),
                          std::format("'{}' is in both 'sidebar.{}' and 'sidebar.{}'; it stays "
                                      "visible",
                                      name->get(), order_key, hidden_key));
        }
    }
}

// [sidebar] devices_order and devices_hidden, Drives' keys before 0.14.2, taken unless the new
// key is there too. The file system, a place before, is first in an old order as it is in Drives,
// unless places_hidden hid it (and places_order did not keep it shown).
void take_old_drive_names(Reader& reader, const toml::node& sidebar,
                          std::vector<std::string>& old_order, std::vector<std::string>& old_hidden,
                          Config::Sidebar& out) {
    const toml::table* table = sidebar.as_table();
    if (table == nullptr) {
        return;
    }
    const auto take = [&](std::string_view old_key, std::string_view new_key,
                          std::vector<std::string>& old, std::vector<std::string>& now) {
        const toml::node* node = table->get(old_key);
        if (node == nullptr) {
            return false;
        }
        if (table->contains(new_key)) {
            reader.report(node->source(),
                          std::format("'sidebar.{}' is the old name of 'sidebar.{}', which is "
                                      "there too; ignored",
                                      old_key, new_key));
            return false;
        }
        now = std::move(old);
        return true;
    };
    const bool old_order_taken = take("devices_order", "drives_order", old_order, out.drives_order);
    take("devices_hidden", "drives_hidden", old_hidden, out.drives_hidden);
    const auto has = [](const std::vector<std::string>& names) {
        return std::ranges::find(names, "filesystem") != names.end();
    };
    const bool hidden = has(out.places_hidden) && !has(out.places_order);
    if (old_order_taken && !hidden && !out.drives_order.empty() &&
        std::ranges::find(out.drives_order, "filesystem") == out.drives_order.end()) {
        out.drives_order.insert(out.drives_order.begin(), "filesystem");
    }
}

void read_document(const toml::table& root, Reader& reader, Config& config,
                   std::array<bool, Config::Syntax::kKeys.size()>& syntax_touched,
                   bool& background_touched) {
    static_assert(config_section_count() == 14);

    for (const auto& [key, node] : root) {
        const std::string_view section = key.str();
        if (section == config_key(ConfigKeyId::font_family).section) {
            reader.read_section(
                node, section,
                {{config_key(ConfigKeyId::font_family).name,
                  [&](const toml::node& value, const std::string& path) {
                      reader.read_string(value, path, config_key(ConfigKeyId::font_family),
                                         config.font.family);
                  }},
                 {config_key(ConfigKeyId::font_monospace).name,
                  [&](const toml::node& value, const std::string& path) {
                      reader.read_string(value, path, config_key(ConfigKeyId::font_monospace),
                                         config.font.monospace);
                  }},
                 {config_key(ConfigKeyId::font_size).name,
                  [&](const toml::node& value, const std::string& path) {
                      reader.read_number(value, path, config_key(ConfigKeyId::font_size),
                                         config.font.size);
                  }}});
        } else if (section == config_key(ConfigKeyId::pointer_double_click_ms).section) {
            reader.read_section(
                node, section,
                {{config_key(ConfigKeyId::pointer_double_click_ms).name,
                  [&](const toml::node& value, const std::string& path) {
                      reader.read_int(value, path, config_key(ConfigKeyId::pointer_double_click_ms),
                                      config.pointer.double_click_ms);
                  }},
                 {config_key(ConfigKeyId::pointer_double_click_distance).name,
                  [&](const toml::node& value, const std::string& path) {
                      reader.read_int(value, path,
                                      config_key(ConfigKeyId::pointer_double_click_distance),
                                      config.pointer.double_click_distance);
                  }}});
        } else if (section == config_key(ConfigKeyId::window_title_bar).section) {
            reader.read_section(
                node, section,
                {{config_key(ConfigKeyId::window_title_bar).name,
                  [&](const toml::node& value, const std::string& path) {
                      std::size_t index =
                          config.window.title_bar == Config::Window::TitleBar::compositor ? 1 : 0;
                      reader.read_enum(value, path, config_key(ConfigKeyId::window_title_bar),
                                       index);
                      config.window.title_bar = index == 1 ? Config::Window::TitleBar::compositor
                                                           : Config::Window::TitleBar::integrated;
                  }},
                 {config_key(ConfigKeyId::window_background_opacity).name,
                  [&](const toml::node& value, const std::string& path) {
                      reader.read_opacity(value, path,
                                          config_key(ConfigKeyId::window_background_opacity),
                                          config.window.background_opacity);
                  }},
                 {config_key(ConfigKeyId::window_corner_radius).name,
                  [&](const toml::node& value, const std::string& path) {
                      reader.read_int(value, path, config_key(ConfigKeyId::window_corner_radius),
                                      config.window.corner_radius);
                  }},
                 {config_key(ConfigKeyId::window_activate_existing).name,
                  [&](const toml::node& value, const std::string& path) {
                      reader.read_bool(value, path, config.window.activate_existing);
                  }}});
        } else if (section == config_key(ConfigKeyId::terminal_program).section) {
            reader.read_section(node, section,
                                {{config_key(ConfigKeyId::terminal_program).name,
                                  [&](const toml::node& value, const std::string& path) {
                                      reader.read_string(value, path,
                                                         config_key(ConfigKeyId::terminal_program),
                                                         config.terminal.program);
                                  }},
                                 {config_key(ConfigKeyId::terminal_args).name,
                                  [&](const toml::node& value, const std::string& path) {
                                      reader.read_strings(value, path, config.terminal.args);
                                  }}});
        } else if (section == config_key(ConfigKeyId::open_programs).section) {
            reader.read_section(node, section,
                                {{config_key(ConfigKeyId::open_programs).name,
                                  [&](const toml::node& value, const std::string& path) {
                                      reader.read_bool(value, path, config.open.programs);
                                  }}});
        } else if (section == config_key(ConfigKeyId::view_per_folder).section) {
            reader.read_section(node, section,
                                {{config_key(ConfigKeyId::view_per_folder).name,
                                  [&](const toml::node& value, const std::string& path) {
                                      reader.read_bool(value, path, config.view.per_folder);
                                  }},
                                 {config_key(ConfigKeyId::view_scrollbar_always_visible).name,
                                  [&](const toml::node& value, const std::string& path) {
                                      reader.read_bool(value, path,
                                                       config.view.scrollbar_always_visible);
                                  }},
                                 {config_key(ConfigKeyId::view_alternate_rows).name,
                                  [&](const toml::node& value, const std::string& path) {
                                      reader.read_bool(value, path, config.view.alternate_rows);
                                  }},
                                 {config_key(ConfigKeyId::view_split_view).name,
                                  [&](const toml::node& value, const std::string& path) {
                                      reader.read_bool(value, path, config.view.split_view);
                                  }},
                                 {config_key(ConfigKeyId::view_open_on_drag).name,
                                  [&](const toml::node& value, const std::string& path) {
                                      reader.read_bool(value, path, config.view.open_on_drag);
                                  }}});
        } else if (section == config_key(ConfigKeyId::syntax_keyword).section) {
            Config::Syntax& syntax = config.syntax;
            const auto colour = [&reader](ConfigKeyId id, std::optional<std::uint32_t>& out,
                                          bool& touched) {
                return [&reader, id, &out, &touched](const toml::node& value,
                                                     const std::string& path) {
                    reader.read_hex(value, path, config_key(id), out, &touched);
                };
            };
            reader.read_section(
                node, section,
                {{config_key(ConfigKeyId::syntax_keyword).name,
                  colour(ConfigKeyId::syntax_keyword, syntax.colours.at(0), syntax_touched.at(0))},
                 {config_key(ConfigKeyId::syntax_type).name,
                  colour(ConfigKeyId::syntax_type, syntax.colours.at(1), syntax_touched.at(1))},
                 {config_key(ConfigKeyId::syntax_string).name,
                  colour(ConfigKeyId::syntax_string, syntax.colours.at(2), syntax_touched.at(2))},
                 {config_key(ConfigKeyId::syntax_number).name,
                  colour(ConfigKeyId::syntax_number, syntax.colours.at(3), syntax_touched.at(3))},
                 {config_key(ConfigKeyId::syntax_comment).name,
                  colour(ConfigKeyId::syntax_comment, syntax.colours.at(4), syntax_touched.at(4))},
                 {config_key(ConfigKeyId::syntax_function).name,
                  colour(ConfigKeyId::syntax_function, syntax.colours.at(5), syntax_touched.at(5))},
                 {config_key(ConfigKeyId::syntax_added).name,
                  colour(ConfigKeyId::syntax_added, syntax.colours.at(6), syntax_touched.at(6))},
                 {config_key(ConfigKeyId::syntax_removed).name,
                  colour(ConfigKeyId::syntax_removed, syntax.colours.at(7), syntax_touched.at(7))},
                 {config_key(ConfigKeyId::syntax_background).name,
                  colour(ConfigKeyId::syntax_background, syntax.background, background_touched)}});
        } else if (section == config_key(ConfigKeyId::sidebar_tree).section) {
            Config::Sidebar& sidebar = config.sidebar;
            if (reader.overlay()) {
                reader.read_section(node, section,
                                    {{config_key(ConfigKeyId::sidebar_tree).name,
                                      [&](const toml::node& value, const std::string& path) {
                                          reader.read_bool(value, path, sidebar.tree);
                                      }}});
            } else {
                std::vector<std::string> old_order;
                std::vector<std::string> old_hidden;
                const auto names = [&](std::span<const std::string_view> allowed,
                                       std::vector<std::string>& out) {
                    return
                        [&reader, allowed, &out](const toml::node& value, const std::string& path) {
                            reader.read_names(value, path, allowed, out);
                        };
                };
                reader.read_section(node, section,
                                    {{config_key(ConfigKeyId::sidebar_tree).name,
                                      [&](const toml::node& value, const std::string& path) {
                                          reader.read_bool(value, path, sidebar.tree);
                                      }},
                                     {config_key(ConfigKeyId::sidebar_places_order).name,
                                      names(kPlaceNames, sidebar.places_order)},
                                     {config_key(ConfigKeyId::sidebar_places_hidden).name,
                                      names(kPlaceNames, sidebar.places_hidden)},
                                     {config_key(ConfigKeyId::sidebar_drives_order).name,
                                      names({}, sidebar.drives_order)},
                                     {config_key(ConfigKeyId::sidebar_drives_hidden).name,
                                      names({}, sidebar.drives_hidden)},
                                     // Their names before 0.14.2, when Drives was Devices.
                                     {"devices_order", names({}, old_order)},
                                     {"devices_hidden", names({}, old_hidden)}});
                report_both(reader, node, "places");
                report_both(reader, node, "drives");
                report_both(reader, node, "devices");
                take_old_drive_names(reader, node, old_order, old_hidden, sidebar);
            }
        } else if (section == config_key(ConfigKeyId::thumbnails_skip).section) {
            reader.read_section(
                node, section,
                {{config_key(ConfigKeyId::thumbnails_skip).name,
                  [&](const toml::node& value, const std::string& path) {
                      // A bad entry is left out alone: the others still keep their folders out.
                      const toml::array* array = value.as_array();
                      if (array == nullptr) {
                          reader.report(value.source(),
                                        std::format("'{}' must be a list of folders, got {}; "
                                                    "ignored",
                                                    path, type_name(value)));
                          return;
                      }
                      std::vector<std::string> folders;
                      for (const toml::node& item : *array) {
                          const auto* folder = item.as_string();
                          if (folder == nullptr) {
                              reader.report(item.source(),
                                            std::format("'{}' must be a list of folders, got {} "
                                                        "in it; left out",
                                                        path, type_name(item)));
                          } else if (folder->get().starts_with('/') || folder->get() == "~" ||
                                     folder->get().starts_with("~/")) {
                              folders.push_back(folder->get());
                          } else {
                              reader.report(item.source(),
                                            std::format("'{}': \"{}\" is not an absolute path "
                                                        "nor under \"~/\"; left out",
                                                        path, folder->get()));
                          }
                      }
                      config.thumbnails.skip = std::move(folders);
                  }},
                 {config_key(ConfigKeyId::thumbnails_skip_removable).name,
                  [&](const toml::node& value, const std::string& path) {
                      reader.read_bool(value, path, config.thumbnails.skip_removable);
                  }}});
        } else if (section == config_key(ConfigKeyId::action).section) {
            if (reader.overlay()) {
                reader.report(key.source(),
                              std::format("'{}' is only allowed in config.toml; ignored", section));
                continue;
            }
            const toml::array* actions = node.as_array();
            if (actions == nullptr) {
                reader.report(node.source(),
                              std::format("'{}' must be a list of tables ([[{}]]), got {}; "
                                          "ignored",
                                          section, section, type_name(node)));
                continue;
            }
            std::size_t number = 0;
            for (const toml::node& action : *actions) {
                read_action(action, ++number, reader, config);
            }
        } else if (section == config_key(ConfigKeyId::icon_follow_accent).section) {
            reader.read_section(node, section,
                                {{config_key(ConfigKeyId::icon_follow_accent).name,
                                  [&](const toml::node& value, const std::string& path) {
                                      reader.read_bool(value, path, config.icon.follow_accent);
                                  }}});
        } else if (section == config_key(ConfigKeyId::network_disconnect_on_quit).section) {
            reader.read_section(node, section,
                                {{config_key(ConfigKeyId::network_disconnect_on_quit).name,
                                  [&](const toml::node& value, const std::string& path) {
                                      reader.read_bool(value, path,
                                                       config.network.disconnect_on_quit);
                                  }}});
        } else if (section == config_key(ConfigKeyId::notifications_long_operations).section) {
            reader.read_section(node, section,
                                {{config_key(ConfigKeyId::notifications_long_operations).name,
                                  [&](const toml::node& value, const std::string& path) {
                                      reader.read_bool(value, path,
                                                       config.notifications.long_operations);
                                  }}});
        } else if (section == config_key(ConfigKeyId::render_software).section) {
            reader.read_section(node, section,
                                {{config_key(ConfigKeyId::render_software).name,
                                  [&](const toml::node& value, const std::string& path) {
                                      reader.read_bool(value, path, config.render.software);
                                  }}});
        } else {
            reader.report(key.source(),
                          std::format("unknown section or key '{}'; ignored", section));
        }
    }
}

}  // namespace

std::filesystem::path default_config_path() {
    const char* xdg = std::getenv("XDG_CONFIG_HOME");  // NOLINT(concurrency-mt-unsafe)
    // The XDG base directory spec ignores relative paths.
    if (xdg != nullptr && xdg[0] == '/') {
        return std::filesystem::path{xdg} / "nordend" / "config.toml";
    }
    const char* home = std::getenv("HOME");  // NOLINT(concurrency-mt-unsafe)
    if (home != nullptr && home[0] != '\0') {
        return std::filesystem::path{home} / ".config" / "nordend" / "config.toml";
    }
    return {};
}

std::filesystem::path settings_overlay_path(const std::filesystem::path& config_path) {
    if (config_path.empty() || !config_path.has_filename()) {
        return {};
    }
    const std::filesystem::path name = config_path.filename();
    if (name == "." || name == "..") {
        return {};
    }
    return config_path.parent_path() / "settings.toml";
}

std::filesystem::path default_settings_path() {
    return settings_overlay_path(default_config_path());
}

ConfigResult parse_config(std::string_view text, std::string_view source, Config base,
                          ConfigMode mode) {
    const bool overlay = mode == ConfigMode::overlay;
    ConfigResult result;
    result.config = std::move(base);
    if (overlay) {
        result.overlay_present = true;
    } else {
        result.config_present = true;
    }
    Reader reader{source, overlay};
    std::array<bool, Config::Syntax::kKeys.size()> syntax_touched{};
    bool background_touched = false;
    toml::table root;
    try {
        root = toml::parse(text, source);
        result.from_file = true;
        result.from_overlay = overlay;
        read_document(root, reader, result.config, syntax_touched, background_touched);
        if (overlay) {
            result.syntax_colour_from_overlay = syntax_touched;
            result.syntax_background_from_overlay = background_touched;
        }
    } catch (const toml::parse_error& e) {
        reader.report(e.source(),
                      std::format("{}; the whole file is ignored, {}", e.description(),
                                  overlay ? "config.toml values kept" : "using defaults"));
    }
    result.problems = reader.take_problems();
    if (overlay) {
        result.overlay_problems = result.problems.size();
    }
    return result;
}

ConfigResult load_config(const std::filesystem::path& path) {
    ConfigResult result;
    const TextFile file = read_text_file(path);
    if (file.status != TextFileStatus::missing) {
        result.config_present = true;
        if (file.status != TextFileStatus::ok) {
            result.problems.push_back(
                std::format("{}: {}; using defaults", path.string(), file.error));
            return result;
        }
        result = parse_config(file.text, path.string());
    }
    const std::filesystem::path overlay_path = settings_overlay_path(path);
    if (overlay_path.empty() || overlay_path == path) {
        return result;
    }
    const TextFile overlay_file = read_text_file(overlay_path, kMaxSettingsOverlayBytes);
    if (overlay_file.status == TextFileStatus::missing) {
        return result;
    }
    result.overlay_present = true;
    if (overlay_file.status != TextFileStatus::ok) {
        result.problems.push_back(std::format("{}: {}; config.toml values kept",
                                              overlay_path.string(), overlay_file.error));
        result.overlay_problems = 1;
        return result;
    }
    ConfigResult overlaid =
        parse_config(overlay_file.text, overlay_path.string(), result.config, ConfigMode::overlay);
    result.config = std::move(overlaid.config);
    result.from_overlay = overlaid.from_file;
    result.overlay_problems = overlaid.problems.size();
    result.syntax_colour_from_overlay = overlaid.syntax_colour_from_overlay;
    result.syntax_background_from_overlay = overlaid.syntax_background_from_overlay;
    result.problems.insert(result.problems.end(),
                           std::make_move_iterator(overlaid.problems.begin()),
                           std::make_move_iterator(overlaid.problems.end()));
    return result;
}

}  // namespace nordend::core
