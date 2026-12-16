#include "nordend/platform/dbus/signature.hpp"

#include "nordend/platform/dbus/limits.hpp"
#include "wire.hpp"

namespace nordend::platform::dbus {
namespace {

// How deep the type being parsed is nested so far.
struct Depth {
    int arrays{0};
    int structs{0};
};

std::expected<std::size_t, Error> parse(std::string_view signature, std::size_t at, Depth depth);

// The dict entry at signature[at], '{': where it ends. Dict entries count toward the struct
// depth limit so total container nesting stays bounded by 32 arrays + 32 struct-like containers.
std::expected<std::size_t, Error> parse_dict_entry(  // NOLINT(misc-no-recursion): depth <= 64
    std::string_view signature, std::size_t at, Depth depth) {
    if (++depth.structs > kMaxStructDepth) {
        return std::unexpected(Error{"structs nested too deep in a signature"});
    }
    if (at + 1 >= signature.size() || !is_basic(signature[at + 1])) {
        return std::unexpected(Error{"dict entry key is not a basic type"});
    }
    if (at + 2 < signature.size() && signature[at + 2] == '}') {
        return std::unexpected(Error{"dict entry without a value"});
    }
    const std::expected<std::size_t, Error> end = parse(signature, at + 2, depth);
    if (!end) {
        return end;
    }
    if (*end >= signature.size()) {
        return std::unexpected(Error{"dict entry not closed"});
    }
    if (signature[*end] != '}') {
        return std::unexpected(Error{"dict entry holds more than two types"});
    }
    return *end + 1;
}

// The single complete type at signature[at]: where it ends. The depth limits bound the recursion.
std::expected<std::size_t, Error> parse(  // NOLINT(misc-no-recursion): depth <= 64
    std::string_view signature, std::size_t at, Depth depth) {
    if (at >= signature.size()) {
        return std::unexpected(Error{"signature ends inside a type"});
    }
    const char code = signature[at];
    if (is_basic(code) || code == 'v') {
        return at + 1;
    }
    switch (code) {
        case 'a':
            if (++depth.arrays > kMaxArrayDepth) {
                return std::unexpected(Error{"arrays nested too deep in a signature"});
            }
            if (at + 1 < signature.size() && signature[at + 1] == '{') {
                return parse_dict_entry(signature, at + 1, depth);
            }
            return parse(signature, at + 1, depth);
        case '(': {
            if (++depth.structs > kMaxStructDepth) {
                return std::unexpected(Error{"structs nested too deep in a signature"});
            }
            std::size_t next = at + 1;
            if (next < signature.size() && signature[next] == ')') {
                return std::unexpected(Error{"empty struct"});
            }
            while (next < signature.size() && signature[next] != ')') {
                const std::expected<std::size_t, Error> end = parse(signature, next, depth);
                if (!end) {
                    return end;
                }
                next = *end;
            }
            if (next >= signature.size()) {
                return std::unexpected(Error{"struct not closed"});
            }
            return next + 1;
        }
        case '{':
            return std::unexpected(Error{"dict entry outside an array"});
        default:
            return std::unexpected(Error{"not a type in a signature"});
    }
}

}  // namespace

namespace wire {

std::expected<void, Error> validate_single_type_at(std::string_view signature, int array_depth,
                                                   int struct_depth) {
    if (signature.size() > kMaxSignatureBytes) {
        return std::unexpected(Error{"signature longer than 255 bytes"});
    }
    const std::expected<std::size_t, Error> end =
        parse(signature, 0, {.arrays = array_depth, .structs = struct_depth});
    if (!end) {
        return std::unexpected(end.error());
    }
    if (*end != signature.size()) {
        return std::unexpected(Error{"more than one type where one is expected"});
    }
    return {};
}

}  // namespace wire

std::expected<void, Error> validate_signature(std::string_view signature) {
    if (signature.size() > kMaxSignatureBytes) {
        return std::unexpected(Error{"signature longer than 255 bytes"});
    }
    std::size_t at = 0;
    while (at < signature.size()) {
        const std::expected<std::size_t, Error> end = parse(signature, at, {});
        if (!end) {
            return std::unexpected(end.error());
        }
        at = *end;
    }
    return {};
}

std::expected<void, Error> validate_single_type(std::string_view signature) {
    return wire::validate_single_type_at(signature, 0, 0);
}

std::size_t single_type_length(std::string_view signature) {
    int open = 0;
    for (std::size_t at = 0; at < signature.size(); ++at) {
        switch (signature[at]) {
            case 'a':
                continue;
            case '(':
            case '{':
                ++open;
                break;
            case ')':
            case '}':
                --open;
                break;
            default:
                break;
        }
        if (open == 0) {
            return at + 1;
        }
    }
    return signature.size();
}

std::size_t alignment(char code) {
    switch (code) {
        case 'n':
        case 'q':
            return 2;
        case 'b':
        case 'i':
        case 'u':
        case 'h':
        case 's':
        case 'o':
        case 'a':
            return 4;
        case 'x':
        case 't':
        case 'd':
        case '(':
        case '{':
            return 8;
        default:  // y, g, v
            return 1;
    }
}

std::size_t fixed_size(char code) {
    switch (code) {
        case 'y':
            return 1;
        case 'n':
        case 'q':
            return 2;
        case 'b':
        case 'i':
        case 'u':
        case 'h':
            return 4;
        case 'x':
        case 't':
        case 'd':
            return 8;
        default:
            return 0;
    }
}

bool is_basic(char code) { return std::string_view{"ybnqiuxtdsogh"}.contains(code); }

}  // namespace nordend::platform::dbus
