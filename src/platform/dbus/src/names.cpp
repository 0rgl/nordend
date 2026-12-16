#include "nordend/platform/dbus/names.hpp"

#include <algorithm>
#include <cstddef>

#include "nordend/platform/dbus/limits.hpp"

namespace nordend::platform::dbus {
namespace {

bool is_letter(char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_'; }

bool is_word(char c) { return is_letter(c) || (c >= '0' && c <= '9'); }

bool is_bus_start(char c) { return is_letter(c) || c == '-'; }

bool is_bus_word(char c) { return is_word(c) || c == '-'; }

// Two elements or more between dots, each a byte `first` takes, then bytes `rest` takes.
bool is_dotted(std::string_view name, bool (*first)(char), bool (*rest)(char)) {
    std::size_t elements = 0;
    std::size_t start = 0;
    for (;;) {
        const std::size_t dot = name.find('.', start);
        const std::string_view element =
            name.substr(start, dot == std::string_view::npos ? dot : dot - start);
        if (element.empty() || !first(element.front()) ||
            !std::ranges::all_of(element.substr(1), rest)) {
            return false;
        }
        ++elements;
        if (dot == std::string_view::npos) {
            return elements >= 2;
        }
        start = dot + 1;
    }
}

}  // namespace

bool is_object_path(std::string_view path) {
    if (path.empty() || path.front() != '/') {
        return false;
    }
    if (path.size() == 1) {
        return true;
    }
    if (path.back() == '/') {
        return false;
    }
    char previous = '/';
    for (const char c : path.substr(1)) {
        const bool empty_element = c == '/' && previous == '/';
        if (empty_element || (c != '/' && !is_word(c))) {
            return false;
        }
        previous = c;
    }
    return true;
}

bool is_interface_name(std::string_view name) {
    return name.size() <= kMaxNameBytes && is_dotted(name, is_letter, is_word);
}

bool is_error_name(std::string_view name) { return is_interface_name(name); }

bool is_member_name(std::string_view name) {
    return !name.empty() && name.size() <= kMaxNameBytes && is_letter(name.front()) &&
           std::ranges::all_of(name.substr(1), is_word);
}

bool is_bus_name(std::string_view name) {
    if (name.empty() || name.size() > kMaxNameBytes) {
        return false;
    }
    if (name.front() == ':') {
        return is_dotted(name.substr(1), is_bus_word, is_bus_word);
    }
    return is_dotted(name, is_bus_start, is_bus_word);
}

}  // namespace nordend::platform::dbus
