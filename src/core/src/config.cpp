#include "nordend/core/config.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <format>
#include <functional>
#include <initializer_list>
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

class Reader {
public:
    // A key inside a section and how to read its value.
    struct Field {
        std::string_view name;
        std::function<void(const toml::node& node, const std::string& path)> read;
    };

    explicit Reader(std::string_view source) : source_{source} {}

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
    void read_hex(const toml::node& node, const std::string& path,
                  std::optional<std::uint32_t>& out) {
        const auto* value = node.as_string();
        if (value == nullptr) {
            report(node.source(), std::format("'{}' must be a colour \"#rrggbb\", got {}; using "
                                              "the theme's",
                                              path, type_name(node)));
            return;
        }
        const std::string_view text = value->get();
        std::uint32_t rgb = 0;
        if (text.size() == 7 && text.front() == '#') {
            const auto [end, error] = std::from_chars(text.data() + 1, text.data() + 7, rgb, 16);
            if (error == std::errc{} && end == text.data() + 7) {
                out = rgb;
                return;
            }
        }
        report(node.source(), std::format("'{}': \"{}\" is not a colour \"#rrggbb\"; using the "
                                          "theme's",
                                          path, text));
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

    void read_opacity(const toml::node& node, const std::string& path, float& out) {
        const auto value = node.value<double>();
        if (!value || !std::isfinite(*value) || *value < 0.0 || *value > 1.0) {
            report(node.source(),
                   std::format("'{}' must be a number between 0 and 1; using {}", path, out));
            return;
        }
        out = static_cast<float>(*value);
    }

    // An integer or a decimal number between min and max.
    void read_number(const toml::node& node, const std::string& path, double min, double max,
                     float& out) {
        const auto value = node.value<double>();
        if (!value || !std::isfinite(*value)) {
            report(node.source(), std::format("'{}' must be a number, got {}; using {:g}", path,
                                              type_name(node), out));
            return;
        }
        if (*value < min || *value > max) {
            report(node.source(),
                   std::format("'{}' must be between {:g} and {:g}, got {:g}; using {:g}", path,
                               min, max, *value, out));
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

private:
    struct Problem {
        toml::source_position where;
        std::string text;
    };

    std::string_view source_;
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

void read_document(const toml::table& root, Reader& reader, Config& config) {
    for (const auto& [key, node] : root) {
        if (key.str() == "font") {
            reader.read_section(node, "font",
                                {{"family",
                                  [&](const toml::node& value, const std::string& path) {
                                      reader.read_string(value, path, config.font.family);
                                  }},
                                 {"monospace",
                                  [&](const toml::node& value, const std::string& path) {
                                      reader.read_string(value, path, config.font.monospace);
                                  }},
                                 {"size", [&](const toml::node& value, const std::string& path) {
                                      reader.read_number(value, path, 8.0, 32.0, config.font.size);
                                  }}});
        } else if (key.str() == "pointer") {
            reader.read_section(
                node, "pointer",
                {{"double_click_ms",
                  [&](const toml::node& value, const std::string& path) {
                      reader.read_int(value, path, 100, 2000, config.pointer.double_click_ms);
                  }},
                 {"double_click_distance", [&](const toml::node& value, const std::string& path) {
                      reader.read_int(value, path, 0, 50, config.pointer.double_click_distance);
                  }}});
        } else if (key.str() == "window") {
            reader.read_section(
                node, "window",
                {{"title_bar",
                  [&](const toml::node& value, const std::string& path) {
                      std::string choice{"integrated"};  // also what a wrong type keeps
                      reader.read_string(value, path, choice);
                      if (choice == "integrated") {
                          config.window.title_bar = Config::Window::TitleBar::integrated;
                      } else if (choice == "compositor") {
                          config.window.title_bar = Config::Window::TitleBar::compositor;
                      } else {
                          reader.report(value.source(),
                                        std::format("'{}' must be \"integrated\" or "
                                                    "\"compositor\"; using \"integrated\"",
                                                    path));
                      }
                  }},
                 {"background_opacity",
                  [&](const toml::node& value, const std::string& path) {
                      reader.read_opacity(value, path, config.window.background_opacity);
                  }},
                 {"corner_radius",
                  [&](const toml::node& value, const std::string& path) {
                      reader.read_int(value, path, 0, 24, config.window.corner_radius);
                  }},
                 {"activate_existing", [&](const toml::node& value, const std::string& path) {
                      reader.read_bool(value, path, config.window.activate_existing);
                  }}});
        } else if (key.str() == "terminal") {
            reader.read_section(node, "terminal",
                                {{"program",
                                  [&](const toml::node& value, const std::string& path) {
                                      reader.read_string(value, path, config.terminal.program);
                                  }},
                                 {"args", [&](const toml::node& value, const std::string& path) {
                                      reader.read_strings(value, path, config.terminal.args);
                                  }}});
        } else if (key.str() == "open") {
            reader.read_section(
                node, "open", {{"programs", [&](const toml::node& value, const std::string& path) {
                                    reader.read_bool(value, path, config.open.programs);
                                }}});
        } else if (key.str() == "view") {
            reader.read_section(node, "view",
                                {{"per_folder",
                                  [&](const toml::node& value, const std::string& path) {
                                      reader.read_bool(value, path, config.view.per_folder);
                                  }},
                                 {"scrollbar_always_visible",
                                  [&](const toml::node& value, const std::string& path) {
                                      reader.read_bool(value, path,
                                                       config.view.scrollbar_always_visible);
                                  }}});
        } else if (key.str() == "syntax") {
            Config::Syntax& syntax = config.syntax;
            const auto colour = [&reader](std::optional<std::uint32_t>& out) {
                return [&reader, &out](const toml::node& value, const std::string& path) {
                    reader.read_hex(value, path, out);
                };
            };
            const auto& keys = Config::Syntax::kKeys;
            reader.read_section(node, "syntax",
                                {{keys[0], colour(syntax.colours[0])},
                                 {keys[1], colour(syntax.colours[1])},
                                 {keys[2], colour(syntax.colours[2])},
                                 {keys[3], colour(syntax.colours[3])},
                                 {keys[4], colour(syntax.colours[4])},
                                 {keys[5], colour(syntax.colours[5])},
                                 {keys[6], colour(syntax.colours[6])},
                                 {keys[7], colour(syntax.colours[7])},
                                 {"background", colour(syntax.background)}});
        } else if (key.str() == "sidebar") {
            Config::Sidebar& sidebar = config.sidebar;
            std::vector<std::string> old_order;
            std::vector<std::string> old_hidden;
            const auto names = [&](std::span<const std::string_view> allowed,
                                   std::vector<std::string>& out) {
                return [&reader, allowed, &out](const toml::node& value, const std::string& path) {
                    reader.read_names(value, path, allowed, out);
                };
            };
            reader.read_section(node, "sidebar",
                                {{"tree",
                                  [&](const toml::node& value, const std::string& path) {
                                      reader.read_bool(value, path, sidebar.tree);
                                  }},
                                 {"places_order", names(kPlaceNames, sidebar.places_order)},
                                 {"places_hidden", names(kPlaceNames, sidebar.places_hidden)},
                                 {"drives_order", names({}, sidebar.drives_order)},
                                 {"drives_hidden", names({}, sidebar.drives_hidden)},
                                 // Their names before 0.14.2, when Drives was Devices.
                                 {"devices_order", names({}, old_order)},
                                 {"devices_hidden", names({}, old_hidden)}});
            report_both(reader, node, "places");
            report_both(reader, node, "drives");
            report_both(reader, node, "devices");
            take_old_drive_names(reader, node, old_order, old_hidden, sidebar);
        } else if (key.str() == "thumbnails") {
            reader.read_section(
                node, "thumbnails",
                {{"skip",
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
                 {"skip_removable", [&](const toml::node& value, const std::string& path) {
                      reader.read_bool(value, path, config.thumbnails.skip_removable);
                  }}});
        } else if (key.str() == "action") {
            const toml::array* actions = node.as_array();
            if (actions == nullptr) {
                reader.report(node.source(),
                              std::format("'action' must be a list of tables ([[action]]), got {}; "
                                          "ignored",
                                          type_name(node)));
                continue;
            }
            std::size_t number = 0;
            for (const toml::node& action : *actions) {
                read_action(action, ++number, reader, config);
            }
        } else if (key.str() == "icon") {
            reader.read_section(
                node, "icon",
                {{"follow_accent", [&](const toml::node& value, const std::string& path) {
                      reader.read_bool(value, path, config.icon.follow_accent);
                  }}});
        } else if (key.str() == "render") {
            reader.read_section(
                node, "render",
                {{"software", [&](const toml::node& value, const std::string& path) {
                      reader.read_bool(value, path, config.render.software);
                  }}});
        } else {
            reader.report(key.source(),
                          std::format("unknown section or key '{}'; ignored", key.str()));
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

ConfigResult parse_config(std::string_view text, std::string_view source) {
    ConfigResult result;
    Reader reader{source};
    toml::table root;
    try {
        root = toml::parse(text, source);
        result.from_file = true;
        read_document(root, reader, result.config);
    } catch (const toml::parse_error& e) {
        reader.report(e.source(), std::format("{}; the whole file is ignored, using defaults",
                                              e.description()));
    }
    result.problems = reader.take_problems();
    return result;
}

ConfigResult load_config(const std::filesystem::path& path) {
    const TextFile file = read_text_file(path);
    if (!file.exists) {
        return {};
    }
    if (!file.error.empty()) {
        ConfigResult result;
        result.problems.push_back(std::format("{}: {}; using defaults", path.string(), file.error));
        return result;
    }
    return parse_config(file.text, path.string());
}

}  // namespace nordend::core
