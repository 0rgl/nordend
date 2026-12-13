#include "xml.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace nordend::formats::document::xml {
namespace {

bool is_space(char c) noexcept { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }

void append_codepoint(std::string& out, std::uint32_t cp) {
    if (cp == 0 || cp > 0x10FFFFU || (cp >= 0xD800U && cp <= 0xDFFFU)) {
        return;
    }
    if (cp < 0x80U) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800U) {
        out.push_back(static_cast<char>(0xC0U | (cp >> 6U)));
        out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
    } else if (cp < 0x10000U) {
        out.push_back(static_cast<char>(0xE0U | (cp >> 12U)));
        out.push_back(static_cast<char>(0x80U | ((cp >> 6U) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
    } else {
        out.push_back(static_cast<char>(0xF0U | (cp >> 18U)));
        out.push_back(static_cast<char>(0x80U | ((cp >> 12U) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | ((cp >> 6U) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
    }
}

bool decode_numeric(std::string_view ref, std::uint32_t& out) noexcept {
    if (ref.empty()) {
        return false;
    }
    std::uint32_t base = 10;
    std::size_t i = 0;
    if (ref[0] == 'x' || ref[0] == 'X') {
        base = 16;
        i = 1;
    }
    if (i >= ref.size()) {
        return false;
    }
    std::uint32_t value = 0;
    for (; i < ref.size(); ++i) {
        const char c = ref[i];
        std::uint32_t digit = 0;
        if (c >= '0' && c <= '9') {
            digit = static_cast<std::uint32_t>(c - '0');
        } else if (base == 16 && c >= 'a' && c <= 'f') {
            digit = 10U + static_cast<std::uint32_t>(c - 'a');
        } else if (base == 16 && c >= 'A' && c <= 'F') {
            digit = 10U + static_cast<std::uint32_t>(c - 'A');
        } else {
            return false;
        }
        value = (value * base) + digit;
        if (value > 0x10FFFFU) {
            return false;
        }
    }
    out = value;
    return true;
}

// Skips <!DOCTYPE ...> including any internal subset [...] without expanding anything.
bool skip_doctype(std::string_view input, std::size_t& pos) noexcept {
    std::size_t brackets = 0;
    char quote = '\0';
    while (pos < input.size()) {
        const char c = input[pos++];
        if (quote != '\0') {
            if (c == quote) {
                quote = '\0';
            }
            continue;
        }
        if (c == '"' || c == '\'') {
            quote = c;
        } else if (c == '[') {
            ++brackets;
            if (brackets > kMaxDepth) {
                return false;
            }
        } else if (c == ']' && brackets > 0) {
            --brackets;
        } else if (c == '>' && brackets == 0) {
            return true;
        }
    }
    return false;
}

bool emit_text(std::string_view raw, Visitor& visitor) {
    if (raw.empty()) {
        return true;
    }
    if (raw.find('&') == std::string_view::npos) {
        return visitor.on_text(raw);
    }
    const std::string decoded = decode_entities(raw);
    return decoded.empty() || visitor.on_text(decoded);
}

}  // namespace

std::string_view local_name(std::string_view tag) noexcept {
    const std::size_t colon = tag.find(':');
    return colon == std::string_view::npos ? tag : tag.substr(colon + 1);
}

std::string_view attr_value(const std::vector<Attribute>& attrs, std::string_view name) noexcept {
    for (const Attribute& attr : attrs) {
        if (attr.name == name) {
            return attr.value;
        }
    }
    const std::string_view wanted = local_name(name);
    for (const Attribute& attr : attrs) {
        if (local_name(attr.name) == wanted) {
            return attr.value;
        }
    }
    return {};
}

std::string decode_entities(std::string_view text) {
    if (text.find('&') == std::string_view::npos) {
        return std::string{text};
    }
    std::string out;
    out.reserve(text.size());
    std::size_t pos = 0;
    while (pos < text.size()) {
        const std::size_t amp = text.find('&', pos);
        if (amp == std::string_view::npos) {
            out.append(text.substr(pos));
            break;
        }
        out.append(text.substr(pos, amp - pos));
        const std::size_t window = std::min<std::size_t>(16, text.size() - (amp + 1));
        const std::string_view head = text.substr(amp + 1, window);
        const std::size_t rel_semi = head.find(';');
        if (rel_semi == std::string_view::npos ||
            head.substr(0, rel_semi).find('&') != std::string_view::npos) {
            out.push_back('&');
            pos = amp + 1;
            continue;
        }
        const std::size_t semi = amp + 1 + rel_semi;
        const std::string_view name = text.substr(amp + 1, semi - amp - 1);
        if (name == "amp") {
            out.push_back('&');
        } else if (name == "lt") {
            out.push_back('<');
        } else if (name == "gt") {
            out.push_back('>');
        } else if (name == "quot") {
            out.push_back('"');
        } else if (name == "apos") {
            out.push_back('\'');
        } else if (!name.empty() && name[0] == '#') {
            std::uint32_t cp = 0;
            if (decode_numeric(name.substr(1), cp)) {
                append_codepoint(out, cp);
            }
        }
        // Any other entity (external, custom DTD entity, etc.) is never expanded.
        pos = semi + 1;
    }
    return out;
}

bool parse(std::string_view input, Visitor& visitor) {
    std::vector<std::string_view> stack;
    stack.reserve(16);
    std::vector<Attribute> attrs;
    std::size_t elements = 0;
    std::size_t pos = 0;
    if (input.size() >= 3 && static_cast<unsigned char>(input[0]) == 0xEFU &&
        static_cast<unsigned char>(input[1]) == 0xBBU &&
        static_cast<unsigned char>(input[2]) == 0xBFU) {
        pos = 3;
    }

    while (pos < input.size()) {
        const std::size_t lt = input.find('<', pos);
        if (lt == std::string_view::npos) {
            if (!stack.empty() && pos < input.size()) {
                static_cast<void>(emit_text(input.substr(pos), visitor));
            }
            return true;
        }
        if (lt > pos && !stack.empty() && !emit_text(input.substr(pos, lt - pos), visitor)) {
            return true;
        }
        pos = lt + 1;
        if (pos >= input.size()) {
            return false;
        }
        // Comments, CDATA, DOCTYPE/declarations.
        if (input[pos] == '!') {
            if (input.substr(pos).starts_with("!--")) {
                const std::size_t end = input.find("-->", pos + 3);
                if (end == std::string_view::npos) {
                    return false;
                }
                pos = end + 3;
                continue;
            }
            if (input.substr(pos).starts_with("![CDATA[")) {
                const std::size_t end = input.find("]]>", pos + 8);
                if (end == std::string_view::npos) {
                    return false;
                }
                if (!stack.empty() && end > pos + 8 &&
                    !visitor.on_text(input.substr(pos + 8, end - (pos + 8)))) {
                    return true;
                }
                pos = end + 3;
                continue;
            }
            if (!skip_doctype(input, pos)) {
                return false;
            }
            continue;
        }
        // Processing instruction <?...?>.
        if (input[pos] == '?') {
            const std::size_t end = input.find("?>", pos + 1);
            if (end == std::string_view::npos) {
                return false;
            }
            pos = end + 2;
            continue;
        }
        // End tag </name>.
        if (input[pos] == '/') {
            ++pos;
            const std::size_t name_start = pos;
            while (pos < input.size() && !is_space(input[pos]) && input[pos] != '>') {
                ++pos;
            }
            const std::string_view name = input.substr(name_start, pos - name_start);
            const std::size_t gt = input.find('>', pos);
            if (gt == std::string_view::npos) {
                return false;
            }
            pos = gt + 1;
            if (!stack.empty() && stack.back() == name) {
                stack.pop_back();
                if (!visitor.on_end(name)) {
                    return true;
                }
            } else {
                // Recover on mismatched closing tags by unwinding only if present on stack.
                std::size_t match = stack.size();
                for (std::size_t i = stack.size(); i-- > 0;) {
                    if (stack[i] == name) {
                        match = i;
                        break;
                    }
                }
                if (match < stack.size()) {
                    while (stack.size() > match) {
                        const std::string_view popped = stack.back();
                        stack.pop_back();
                        if (!visitor.on_end(popped)) {
                            return true;
                        }
                    }
                }
            }
            continue;
        }
        // Start tag <name attr="val" ... [/]>.
        const std::size_t name_start = pos;
        while (pos < input.size() && !is_space(input[pos]) && input[pos] != '>' &&
               input[pos] != '/') {
            ++pos;
        }
        const std::string_view tag = input.substr(name_start, pos - name_start);
        if (tag.empty()) {
            return false;
        }
        ++elements;
        if (elements > kMaxElements) {
            return false;
        }
        attrs.clear();
        std::size_t attr_bytes = 0;
        bool self_closing = false;
        while (pos < input.size()) {
            while (pos < input.size() && is_space(input[pos])) {
                ++pos;
            }
            if (pos >= input.size()) {
                return false;
            }
            if (input[pos] == '>') {
                ++pos;
                break;
            }
            if (input[pos] == '/') {
                self_closing = true;
                ++pos;
                if (pos < input.size() && input[pos] == '>') {
                    ++pos;
                    break;
                }
                return false;
            }
            const std::size_t aname_start = pos;
            while (pos < input.size() && !is_space(input[pos]) && input[pos] != '=' &&
                   input[pos] != '>' && input[pos] != '/') {
                ++pos;
            }
            const std::string_view aname = input.substr(aname_start, pos - aname_start);
            if (aname.empty()) {
                return false;
            }
            while (pos < input.size() && is_space(input[pos])) {
                ++pos;
            }
            std::string_view raw_val;
            if (pos < input.size() && input[pos] == '=') {
                ++pos;
                while (pos < input.size() && is_space(input[pos])) {
                    ++pos;
                }
                if (pos >= input.size()) {
                    return false;
                }
                if (input[pos] == '"' || input[pos] == '\'') {
                    const char quote = input[pos++];
                    const std::size_t val_start = pos;
                    const std::size_t val_end = input.find(quote, pos);
                    if (val_end == std::string_view::npos) {
                        return false;
                    }
                    raw_val = input.substr(val_start, val_end - val_start);
                    pos = val_end + 1;
                } else {
                    const std::size_t val_start = pos;
                    while (pos < input.size() && !is_space(input[pos]) && input[pos] != '>' &&
                           input[pos] != '/') {
                        ++pos;
                    }
                    raw_val = input.substr(val_start, pos - val_start);
                }
            }
            if (attrs.size() < kMaxAttributes && attr_bytes + raw_val.size() <= kMaxAttrBytes) {
                std::string val = decode_entities(raw_val);
                attr_bytes += val.size();
                attrs.push_back({.name = aname, .value = std::move(val)});
            }
        }
        if (!self_closing) {
            if (stack.size() >= kMaxDepth) {
                return false;
            }
            stack.push_back(tag);
        }
        if (!visitor.on_start(tag, attrs)) {
            return true;
        }
        if (self_closing && !visitor.on_end(tag)) {
            return true;
        }
    }
    return true;
}

}  // namespace nordend::formats::document::xml
