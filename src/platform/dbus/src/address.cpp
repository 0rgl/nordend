#include "nordend/platform/dbus/address.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdlib>
#include <sys/stat.h>
#include <sys/un.h>

namespace nordend::platform::dbus {
namespace {

constexpr std::string_view kDefaultSystemBusPath = "/run/dbus/system_bus_socket";
// Both filesystem paths (need trailing NUL) and abstract names (need leading NUL) leave
// sizeof(sun_path) - 1 usable bytes.
constexpr std::size_t kMaxUnixTargetBytes = sizeof(sockaddr_un::sun_path) - 1;

int hex_digit(char c) noexcept {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return 10 + (c - 'a');
    }
    if (c >= 'A' && c <= 'F') {
        return 10 + (c - 'A');
    }
    return -1;
}

bool is_hex_string(std::string_view text) noexcept {
    if (text.empty() || (text.size() % 2U) != 0U) {
        return false;
    }
    return std::ranges::all_of(text, [](char c) { return hex_digit(c) >= 0; });
}

bool is_unencoded_address_char(unsigned char c) noexcept {
    if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')) {
        return true;
    }
    return c == '-' || c == '_' || c == '/' || c == '.' || c == '\\' || c == '*';
}

std::expected<std::string, Error> percent_decode(std::string_view value) {
    std::string decoded;
    decoded.reserve(value.size());
    for (std::size_t i = 0; i < value.size(); ++i) {
        const char c = value[i];
        if (c == '%') {
            if (i + 2 >= value.size()) {
                return std::unexpected(Error{"truncated percent escape in D-Bus address"});
            }
            const int hi = hex_digit(value[i + 1]);
            const int lo = hex_digit(value[i + 2]);
            if (hi < 0 || lo < 0) {
                return std::unexpected(Error{"invalid percent escape in D-Bus address"});
            }
            const unsigned byte = (static_cast<unsigned>(hi) << 4U) | static_cast<unsigned>(lo);
            decoded.push_back(static_cast<char>(byte));
            i += 2;
        } else {
            if (!is_unencoded_address_char(static_cast<unsigned char>(c))) {
                return std::unexpected(Error{"unescaped character in D-Bus address value"});
            }
            decoded.push_back(c);
        }
    }
    return decoded;
}

std::expected<Address, Error> parse_unix_params(std::string_view params) {
    if (params.empty()) {
        return std::unexpected(Error{"empty unix D-Bus address"});
    }

    bool has_path = false;
    bool has_abstract = false;
    bool has_guid = false;
    Address result;

    std::size_t pos = 0;
    while (true) {
        const std::size_t comma = params.find(',', pos);
        const std::string_view pair =
            comma == std::string_view::npos ? params.substr(pos) : params.substr(pos, comma - pos);
        if (pair.empty()) {
            return std::unexpected(Error{"empty parameter in unix D-Bus address"});
        }
        const std::size_t eq = pair.find('=');
        if (eq == std::string_view::npos || eq == 0 || eq + 1 == pair.size()) {
            return std::unexpected(Error{"malformed parameter in unix D-Bus address"});
        }
        const std::string_view key = pair.substr(0, eq);
        const std::string_view raw_value = pair.substr(eq + 1);
        const std::expected<std::string, Error> decoded = percent_decode(raw_value);
        if (!decoded) {
            return std::unexpected(decoded.error());
        }

        if (key == "path") {
            if (has_path || has_abstract) {
                return std::unexpected(Error{"conflicting unix D-Bus address keys"});
            }
            if (decoded->empty()) {
                return std::unexpected(Error{"empty unix socket path"});
            }
            if (decoded->contains('\0')) {
                return std::unexpected(Error{"NUL byte in unix socket path"});
            }
            if (decoded->size() > kMaxUnixTargetBytes) {
                return std::unexpected(Error{"unix socket path too long"});
            }
            has_path = true;
            result.kind = AddressKind::unix_path;
            result.target = *decoded;
        } else if (key == "abstract") {
            if (has_path || has_abstract) {
                return std::unexpected(Error{"conflicting unix D-Bus address keys"});
            }
            if (decoded->empty()) {
                return std::unexpected(Error{"empty unix abstract socket name"});
            }
            if (decoded->size() > kMaxUnixTargetBytes) {
                return std::unexpected(Error{"unix abstract socket name too long"});
            }
            has_abstract = true;
            result.kind = AddressKind::unix_abstract;
            result.target = *decoded;
        } else if (key == "guid") {
            if (has_guid) {
                return std::unexpected(Error{"duplicate guid in unix D-Bus address"});
            }
            if (!is_hex_string(*decoded)) {
                return std::unexpected(Error{"invalid guid in unix D-Bus address"});
            }
            has_guid = true;
            result.guid = *decoded;
        } else {
            return std::unexpected(Error{"unsupported key in unix D-Bus address"});
        }

        if (comma == std::string_view::npos) {
            break;
        }
        pos = comma + 1;
    }

    if (!has_path && !has_abstract) {
        return std::unexpected(Error{"unix D-Bus address missing path or abstract"});
    }
    return result;
}

std::string_view read_env(const char* name) noexcept {
    const char* value = std::getenv(name);
    if (value == nullptr) {
        return {};
    }
    return value;
}

}  // namespace

std::expected<Address, Error> parse_address(std::string_view spec) {
    if (spec.empty()) {
        return std::unexpected(Error{"empty D-Bus address"});
    }

    bool saw_unsupported = false;
    bool found = false;
    Address chosen;

    std::size_t pos = 0;
    while (true) {
        const std::size_t semi = spec.find(';', pos);
        const std::string_view entry =
            semi == std::string_view::npos ? spec.substr(pos) : spec.substr(pos, semi - pos);
        if (entry.empty()) {
            return std::unexpected(Error{"empty entry in D-Bus address"});
        }
        const std::size_t colon = entry.find(':');
        if (colon == std::string_view::npos || colon == 0) {
            return std::unexpected(Error{"missing transport in D-Bus address"});
        }
        const std::string_view transport = entry.substr(0, colon);
        const std::string_view params = entry.substr(colon + 1);

        if (!found) {
            if (transport == "unix") {
                const std::expected<Address, Error> parsed = parse_unix_params(params);
                if (!parsed) {
                    return std::unexpected(parsed.error());
                }
                chosen = *parsed;
                found = true;
            } else {
                saw_unsupported = true;
            }
        }

        if (semi == std::string_view::npos) {
            break;
        }
        pos = semi + 1;
    }

    if (found) {
        return chosen;
    }
    if (saw_unsupported) {
        return std::unexpected(Error{"unsupported D-Bus transport"});
    }
    return std::unexpected(Error{"empty D-Bus address"});
}

std::expected<Address, Error> resolve_session_bus_address(std::string_view env_address,
                                                          std::string_view xdg_runtime_dir) {
    if (!env_address.empty()) {
        return parse_address(env_address);
    }
    if (xdg_runtime_dir.empty() || xdg_runtime_dir.front() != '/') {
        return std::unexpected(Error{"session D-Bus address not set"});
    }
    std::string path;
    path.reserve(xdg_runtime_dir.size() + 4);
    path.append(xdg_runtime_dir);
    while (path.size() > 1 && path.back() == '/') {
        path.pop_back();
    }
    if (path.back() != '/') {
        path.push_back('/');
    }
    path.append("bus");
    if (path.size() > kMaxUnixTargetBytes) {
        return std::unexpected(Error{"unix socket path too long"});
    }
    struct stat info{};
    if (::stat(path.c_str(), &info) != 0 || !S_ISSOCK(info.st_mode)) {
        return std::unexpected(Error{"session D-Bus socket not found"});
    }
    return Address{.kind = AddressKind::unix_path, .target = std::move(path), .guid = {}};
}

std::expected<Address, Error> session_bus_address() {
    return resolve_session_bus_address(read_env("DBUS_SESSION_BUS_ADDRESS"),
                                       read_env("XDG_RUNTIME_DIR"));
}

std::expected<Address, Error> resolve_system_bus_address(std::string_view env_address) {
    if (!env_address.empty()) {
        return parse_address(env_address);
    }
    return Address{
        .kind = AddressKind::unix_path,
        .target = std::string{kDefaultSystemBusPath},
        .guid = {},
    };
}

std::expected<Address, Error> system_bus_address() {
    return resolve_system_bus_address(read_env("DBUS_SYSTEM_BUS_ADDRESS"));
}

}  // namespace nordend::platform::dbus
