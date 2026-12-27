#include "nordend/fs/places.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <format>
#include <functional>
#include <iterator>
#include <linux/magic.h>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <poll.h>
#include <ranges>
#include <set>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <system_error>
#include <unistd.h>
#include <utility>
#include <vector>

#include "nordend/core/file.hpp"
#include "nordend/core/i18n.hpp"
#include "nordend/core/log.hpp"
#include "nordend/fs/measure.hpp"
#include "nordend/fs/trash.hpp"

namespace nordend::fs {
namespace {

struct UserDirKind {
    std::string_view key;
    std::string_view name;  // its usual name in the home, without user-dirs.dirs
    std::string_view icon;
    std::string_view place;  // Place::key
};

// The user dirs the sidebar shows, in its order (templates and public share are left out).
constexpr std::array<UserDirKind, 6> kUserDirs{{
    {.key = "DESKTOP", .name = "Desktop", .icon = "device-desktop", .place = "desktop"},
    {.key = "DOCUMENTS", .name = "Documents", .icon = "file-text", .place = "documents"},
    {.key = "DOWNLOAD", .name = "Downloads", .icon = "download", .place = "downloads"},
    {.key = "MUSIC", .name = "Music", .icon = "music", .place = "music"},
    {.key = "PICTURES", .name = "Pictures", .icon = "photo", .place = "pictures"},
    {.key = "VIDEOS", .name = "Videos", .icon = "movie", .place = "videos"},
}};

constexpr std::array<std::string_view, 3> kMountRoots{"/run/media/", "/media/", "/mnt/"};

std::string_view trim(std::string_view text) {
    const std::size_t first = text.find_first_not_of(" \t\r");
    if (first == std::string_view::npos) {
        return {};
    }
    return text.substr(first, text.find_last_not_of(" \t\r") - first + 1);
}

// Calls line(text) for every line of text.
template <typename Fn>
void for_each_line(std::string_view text, const Fn& line) {
    while (!text.empty()) {
        const std::size_t end = std::min(text.find('\n'), text.size());
        line(text.substr(0, end));
        text.remove_prefix(std::min(end + 1, text.size()));
    }
}

int hex_digit(char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

// "%20" -> " "; a malformed escape is kept as it is.
std::string percent_decode(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '%' && i + 2 < text.size()) {
            const int high = hex_digit(text[i + 1]);
            const int low = hex_digit(text[i + 2]);
            if (high >= 0 && low >= 0) {
                out += static_cast<char>((high * 16) + low);
                i += 2;
                continue;
            }
        }
        out += text[i];
    }
    return out;
}

// "\040" -> " ", as the kernel escapes spaces, tabs, newlines and backslashes in mountinfo.
std::string octal_decode(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\\' && i + 3 < text.size()) {
            const std::string_view digits = text.substr(i + 1, 3);
            if (std::ranges::all_of(digits, [](char c) { return c >= '0' && c <= '7'; })) {
                out += static_cast<char>(((digits[0] - '0') * 64) + ((digits[1] - '0') * 8) +
                                         (digits[2] - '0'));
                i += 3;
                continue;
            }
        }
        out += text[i];
    }
    return out;
}

std::string label_of(const std::filesystem::path& path) {
    const std::filesystem::path name = path.filename();
    return name.empty() ? path.string() : name.string();
}

bool is_folder(const std::filesystem::path& path) {
    std::error_code ignored;
    return std::filesystem::is_directory(path, ignored);
}

std::string ascii_lower(std::string_view text) {
    std::string out(text.size(), '\0');
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        out[i] = c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
    }
    return out;
}

bool is_network_scheme(std::string_view scheme) {
    static constexpr std::array<std::string_view, 8> kSchemes{"smb",  "sftp",  "ssh", "ftp",
                                                              "ftps", "ftpis", "dav", "davs"};
    return std::ranges::find(kSchemes, scheme) != kSchemes.end();
}

bool decode_strict(std::string_view raw, bool reject_slash, std::string& out) {
    out.clear();
    out.reserve(raw.size());
    for (std::size_t i = 0; i < raw.size(); ++i) {
        char c = raw[i];
        if (c == '%') {
            if (i + 2 >= raw.size()) {
                return false;
            }
            const int hi = hex_digit(raw[i + 1]);
            const int lo = hex_digit(raw[i + 2]);
            if (hi < 0 || lo < 0) {
                return false;
            }
            const auto byte = static_cast<unsigned char>((hi << 4) | lo);
            if (byte < 0x20U || byte == 0x7FU || (reject_slash && byte == '/')) {
                return false;
            }
            c = static_cast<char>(byte);
            i += 2;
        } else {
            const auto byte = static_cast<unsigned char>(c);
            if (byte < 0x20U || byte == 0x7FU) {
                return false;
            }
        }
        out.push_back(c);
    }
    return true;
}

struct ParsedNetworkBookmark {
    std::string clean_uri;
    std::string key;
    std::string scheme;
    std::string host;
    std::string default_label;
    std::string label;
    bool has_path_segment{false};
};

std::optional<ParsedNetworkBookmark> parse_network_bookmark_line(std::string_view line) {
    line = trim(line);
    if (line.empty()) {
        return std::nullopt;
    }
    const std::size_t space = line.find(' ');
    const std::string_view raw_uri = line.substr(0, space);
    if (raw_uri.size() > 4096U) {
        return std::nullopt;
    }
    const std::size_t sep = raw_uri.find("://");
    if (sep == std::string_view::npos || sep == 0) {
        return std::nullopt;
    }
    const std::string scheme = ascii_lower(raw_uri.substr(0, sep));
    if (!is_network_scheme(scheme)) {
        return std::nullopt;
    }
    std::string_view rest = raw_uri.substr(sep + 3);
    std::string_view suffix;
    if (const std::size_t q_or_hash = rest.find_first_of("?#");
        q_or_hash != std::string_view::npos) {
        suffix = rest.substr(q_or_hash);
        rest = rest.substr(0, q_or_hash);
    }
    const std::size_t path_start = rest.find('/');
    const std::string_view authority =
        path_start == std::string_view::npos ? rest : rest.substr(0, path_start);
    const std::string_view raw_path =
        path_start == std::string_view::npos ? std::string_view{} : rest.substr(path_start);
    if (authority.empty()) {
        return std::nullopt;
    }

    std::string_view raw_user;
    std::string_view hostport = authority;
    if (const std::size_t at = authority.rfind('@'); at != std::string_view::npos) {
        const std::string_view userinfo = authority.substr(0, at);
        hostport = authority.substr(at + 1);
        const std::size_t colon = userinfo.find(':');
        raw_user = colon == std::string_view::npos ? userinfo : userinfo.substr(0, colon);
        std::string check_user;
        if (!decode_strict(raw_user, false, check_user)) {
            return std::nullopt;
        }
    }
    if (hostport.empty()) {
        return std::nullopt;
    }

    std::string host;
    std::string_view port_part;
    if (hostport.front() == '[') {
        const std::size_t close = hostport.find(']');
        if (close == std::string_view::npos || close <= 1) {
            return std::nullopt;
        }
        host = std::string{hostport.substr(0, close + 1)};
        port_part = hostport.substr(close + 1);
        if (!port_part.empty() && port_part.front() != ':') {
            return std::nullopt;
        }
    } else {
        const std::size_t colon = hostport.find(':');
        const std::string_view raw_host =
            colon == std::string_view::npos ? hostport : hostport.substr(0, colon);
        if (colon != std::string_view::npos) {
            port_part = hostport.substr(colon);
        }
        if (!decode_strict(raw_host, true, host) || host.empty() ||
            host.find_first_of("/[]: \t") != std::string::npos) {
            return std::nullopt;
        }
    }
    if (!port_part.empty()) {
        const std::string_view digits = port_part.substr(1);
        if (digits.empty() || digits.size() > 5 ||
            !std::ranges::all_of(digits, [](char c) { return c >= '0' && c <= '9'; })) {
            return std::nullopt;
        }
    }

    std::vector<std::string> segments;
    for (std::size_t pos = 0; pos < raw_path.size();) {
        const std::size_t slash = raw_path.find('/', pos);
        const std::size_t end = slash == std::string_view::npos ? raw_path.size() : slash;
        const std::string_view seg = raw_path.substr(pos, end - pos);
        if (!seg.empty()) {
            std::string decoded;
            if (!decode_strict(seg, true, decoded)) {
                return std::nullopt;
            }
            if (decoded != "." && decoded != "..") {
                segments.push_back(std::move(decoded));
            }
        }
        if (slash == std::string_view::npos) {
            break;
        }
        pos = slash + 1;
    }

    std::string clean_uri = scheme + "://";
    if (!raw_user.empty()) {
        clean_uri += raw_user;
        clean_uri += '@';
    }
    clean_uri += hostport;
    clean_uri += raw_path;
    clean_uri += suffix;

    std::string key = scheme + "://";
    if (!raw_user.empty()) {
        key += raw_user;
        key += '@';
    }
    key += ascii_lower(host);
    key += port_part;
    std::string_view norm_path = raw_path;
    while (norm_path.size() > 1 && norm_path.ends_with('/')) {
        norm_path.remove_suffix(1);
    }
    if (!norm_path.empty() && norm_path != "/") {
        key += norm_path;
    }

    const std::string default_label =
        segments.empty() ? host : core::trf("{} on {}", segments.back(), host);
    const std::string_view file_label =
        space == std::string_view::npos ? std::string_view{} : trim(line.substr(space + 1));

    return ParsedNetworkBookmark{
        .clean_uri = std::move(clean_uri),
        .key = std::move(key),
        .scheme = scheme,
        .host = host,
        .default_label = default_label,
        .label = file_label.empty() ? default_label : std::string{file_label},
        .has_path_segment = !segments.empty(),
    };
}

std::string network_bookmark_key(std::string_view uri) {
    const std::optional<ParsedNetworkBookmark> parsed = parse_network_bookmark_line(uri);
    return parsed ? parsed->key : std::string{};
}

Place place_of(ParsedNetworkBookmark parsed) {
    Place place{.section = Place::Section::network,
                .label = std::move(parsed.label),
                .path = {},
                .icon = "server",
                .disk = {.volume = {}, .mounted = false}};
    place.network = {.uri = std::move(parsed.clean_uri),
                     .scheme = std::move(parsed.scheme),
                     .host = std::move(parsed.host),
                     .default_label = std::move(parsed.default_label)};
    return place;
}

constexpr std::string_view kNextcloud = "nextcloud://";

void escape_byte(std::string& out, char byte) {
    static constexpr std::string_view kHex = "0123456789ABCDEF";
    const auto value = static_cast<unsigned char>(byte);
    out += '%';
    out += kHex[value >> 4U];
    out += kHex[value & 0x0FU];
}

// Spaces, control characters and what is not ASCII; the escapes already there stay.
std::string escape_typed(std::string_view text) {
    std::string out;
    for (const char c : text) {
        if (const auto byte = static_cast<unsigned char>(c); byte <= 0x20U || byte >= 0x7FU) {
            escape_byte(out, c);
        } else {
            out += c;
        }
    }
    return out;
}

// One part of an address (a user, a share): everything but the unreserved characters.
std::string escape_part(std::string_view text) {
    std::string out;
    for (const char c : text) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
            std::string_view{"-._~"}.contains(c)) {
            out += c;
        } else {
            escape_byte(out, c);
        }
    }
    return out;
}

std::string escape_path(const std::filesystem::path& path) {
    std::string out;
    for (const std::filesystem::path& part : path) {
        if (part != "/" && part != "." && !part.empty()) {
            out += '/';
            out += escape_part(part.native());
        }
    }
    return out;
}

// The address of the mount called name in gvfs's folder: "<type>:<key>=<value>,...", its values
// escaped as in an address.
std::optional<std::string> address_of_mount(std::string_view name) {
    const std::size_t colon = name.find(':');
    if (colon == std::string_view::npos) {
        return std::nullopt;
    }
    const std::string_view type = name.substr(0, colon);
    std::map<std::string, std::string, std::less<>> items;
    for (std::string_view rest = name.substr(colon + 1); !rest.empty();) {
        const std::string_view item = rest.substr(0, rest.find(','));
        rest.remove_prefix(std::min(item.size() + 1, rest.size()));
        const std::size_t equals = item.find('=');
        std::string value;
        if (equals == std::string_view::npos ||
            !decode_strict(item.substr(equals + 1), false, value)) {
            return std::nullopt;
        }
        items.insert_or_assign(std::string{item.substr(0, equals)}, std::move(value));
    }
    const auto item = [&items](std::string_view key) {
        const auto it = items.find(key);
        return it == items.end() ? std::string{} : it->second;
    };

    const bool smb = type == "smb-share" || type == "smb-server";
    std::string scheme{smb ? "smb" : type};
    if (type == "dav") {
        scheme = item("ssl") == "true" ? "davs" : "dav";
    }
    std::string host = item(smb ? "server" : "host");
    if (!is_network_scheme(scheme) || host.empty()) {
        return std::nullopt;
    }
    if (host.contains(':') && !host.starts_with('[')) {
        host = '[' + host + ']';
    }
    std::string address = scheme + "://";
    if (const std::string user = item("user"); !user.empty()) {
        const std::string domain = item("domain");
        address += domain.empty() ? std::string{} : escape_part(domain) + ';';
        address += escape_part(user) + '@';
    }
    address += host.starts_with('[') ? host : escape_part(host);
    if (const std::string port = item("port"); !port.empty()) {
        address += ':' + port;
    }
    if (const std::string share = item("share"); !share.empty()) {
        address += '/' + escape_part(share);
    }
    return address + escape_path(item("prefix"));
}

}  // namespace

PlaceSources PlaceSources::from_environment() {
    PlaceSources sources;
    const char* const home = std::getenv("HOME");  // NOLINT(concurrency-mt-unsafe): at start
    sources.home = home != nullptr && *home != '\0' ? home : "/";
    const char* const config = std::getenv("XDG_CONFIG_HOME");  // NOLINT(concurrency-mt-unsafe)
    sources.config_home = config != nullptr && *config == '/' ? std::filesystem::path{config}
                                                              : sources.home / ".config";
    sources.fstab = "/etc/fstab";
    return sources;
}

std::vector<UserDir> parse_user_dirs(std::string_view text, const std::filesystem::path& home) {
    std::vector<UserDir> dirs;
    for_each_line(text, [&](std::string_view line) {
        line = trim(line);
        if (line.empty() || line.front() == '#' || !line.starts_with("XDG_")) {
            return;
        }
        const std::size_t equals = line.find('=');
        if (equals == std::string_view::npos) {
            return;
        }
        std::string_view key = trim(line.substr(4, equals - 4));
        if (!key.ends_with("_DIR")) {
            return;
        }
        key.remove_suffix(4);
        std::string_view value = trim(line.substr(equals + 1));
        if (value.size() < 2 || value.front() != '"' || value.back() != '"') {
            return;
        }
        value = value.substr(1, value.size() - 2);
        std::filesystem::path path;
        if (value == "$HOME" || value == "$HOME/") {
            return;  // the home itself: disabled
        }
        if (value.starts_with("$HOME/")) {
            path = home / std::string{value.substr(6)};
        } else if (value.starts_with('/')) {
            path = std::string{value};
        } else {
            return;  // the spec allows only these two forms
        }
        if (path.lexically_normal() == home.lexically_normal()) {
            return;
        }
        dirs.push_back({.key = std::string{key}, .path = std::move(path)});
    });
    return dirs;
}

std::vector<Place> parse_bookmarks(std::string_view text) {
    std::vector<Place> places;
    for_each_line(text, [&](std::string_view line) {
        line = trim(line);
        if (!line.starts_with("file://")) {
            return;
        }
        const std::size_t space = line.find(' ');
        const std::string_view uri = line.substr(0, space);
        const std::string path = percent_decode(uri.substr(7));
        if (path.empty() || path.front() != '/') {
            return;  // file://host/path: not ours
        }
        const std::string_view label =
            space == std::string_view::npos ? std::string_view{} : trim(line.substr(space + 1));
        places.push_back({.section = Place::Section::bookmarks,
                          .label = label.empty() ? label_of(path) : std::string{label},
                          .path = path,
                          .icon = "bookmark",
                          .disk = {}});
    });
    return places;
}

std::vector<Place> parse_network_bookmarks(std::string_view text) {
    std::vector<Place> places;
    std::set<std::string> seen;
    for_each_line(text, [&](std::string_view line) {
        std::optional<ParsedNetworkBookmark> parsed = parse_network_bookmark_line(line);
        if (!parsed || !seen.insert(parsed->key).second) {
            return;
        }
        places.push_back(place_of(std::move(*parsed)));
    });
    return places;
}

namespace {

// The local folder a bookmarks line names; nullopt for anything else.
std::optional<std::filesystem::path> bookmark_folder(std::string_view line) {
    line = trim(line);
    if (!line.starts_with("file://")) {
        return std::nullopt;
    }
    const std::string path = percent_decode(line.substr(7, line.find(' ') - 7));
    if (path.empty() || path.front() != '/') {
        return std::nullopt;
    }
    return std::filesystem::path{path}.lexically_normal();
}

// path normalized, without a trailing slash ("/a/b/" is "/a/b"; "/" stays).
std::filesystem::path plain_folder(const std::filesystem::path& path) {
    std::filesystem::path normal = path.lexically_normal();
    return normal.has_filename() || normal == normal.root_path() ? normal : normal.parent_path();
}

bool same_folder(const std::filesystem::path& a, const std::filesystem::path& b) {
    return plain_folder(a) == plain_folder(b);
}

}  // namespace

std::filesystem::path bookmarks_file(const PlaceSources& sources) {
    return sources.config_home / "gtk-3.0" / "bookmarks";
}

std::optional<std::string> add_bookmark(std::string_view text,
                                        const std::filesystem::path& folder) {
    bool present = false;
    for_each_line(text, [&](std::string_view line) {
        if (const std::optional<std::filesystem::path> path = bookmark_folder(line)) {
            present = present || same_folder(*path, folder);
        }
    });
    if (present) {
        return std::nullopt;
    }
    std::string out{text};
    if (!out.empty() && out.back() != '\n') {
        out += '\n';
    }
    out += core::file_uri(plain_folder(folder));
    out += '\n';
    return out;
}

std::optional<std::string> remove_bookmark(std::string_view text,
                                           const std::filesystem::path& folder) {
    std::string out;
    bool removed = false;
    while (!text.empty()) {
        const std::size_t end = std::min(text.find('\n'), text.size());
        const std::string_view line = text.substr(0, std::min(end + 1, text.size()));
        const std::optional<std::filesystem::path> path = bookmark_folder(text.substr(0, end));
        if (path && same_folder(*path, folder)) {
            removed = true;
        } else {
            out += line;
        }
        text.remove_prefix(line.size());
    }
    if (!removed) {
        return std::nullopt;
    }
    return out;
}

namespace {

// A bookmarks file as lines (without their newlines), and back.
struct BookmarkLines {
    std::vector<std::string> lines;
    bool final_newline{false};

    explicit BookmarkLines(std::string_view text) : final_newline{text.ends_with('\n')} {
        for_each_line(text, [&](std::string_view line) { lines.emplace_back(line); });
    }

    // The first line naming folder.
    [[nodiscard]] std::optional<std::size_t> find(const std::filesystem::path& folder) const {
        for (std::size_t i = 0; i < lines.size(); ++i) {
            const std::optional<std::filesystem::path> path = bookmark_folder(lines[i]);
            if (path && same_folder(*path, folder)) {
                return i;
            }
        }
        return std::nullopt;
    }

    [[nodiscard]] std::string text() const {
        std::string out;
        for (std::size_t i = 0; i < lines.size(); ++i) {
            out += lines[i];
            if (i + 1 < lines.size() || final_newline) {
                out += '\n';
            }
        }
        return out;
    }
};

// A bookmark line's URI as written ("file:///a%20b"), and its label (" Label", the space
// included; empty when none).
std::pair<std::string_view, std::string_view> split_bookmark(std::string_view line) {
    line = trim(line);
    const std::size_t space = line.find(' ');
    if (space == std::string_view::npos) {
        return {line, {}};
    }
    return {line.substr(0, space), line.substr(space)};
}

}  // namespace

std::optional<std::string> rename_bookmark(std::string_view text,
                                           const std::filesystem::path& folder,
                                           std::string_view label) {
    BookmarkLines file{text};
    const std::optional<std::size_t> at = file.find(folder);
    if (!at) {
        return std::nullopt;
    }
    std::string& line = file.lines[*at];
    std::string uri{split_bookmark(line).first};
    // One line: a newline or a tab in the label would break the file, or GTK's reading of it.
    std::string clean;
    for (const char c : trim(label)) {
        clean += c == '\n' || c == '\r' || c == '\t' ? ' ' : c;
    }
    const std::optional<std::filesystem::path> path = bookmark_folder(line);
    if (!clean.empty() && clean != label_of(plain_folder(path.value_or(folder)))) {
        uri += ' ';
        uri += clean;
    }
    line = std::move(uri);
    return file.text();
}

std::optional<std::string> repoint_bookmark(std::string_view text,
                                            const std::filesystem::path& from,
                                            const std::filesystem::path& to) {
    BookmarkLines file{text};
    const std::optional<std::size_t> at = file.find(from);
    if (!at) {
        return std::nullopt;
    }
    std::string& line = file.lines[*at];
    line = core::file_uri(plain_folder(to)) + std::string{split_bookmark(line).second};
    return file.text();
}

std::optional<std::string> move_bookmark(std::string_view text, const std::filesystem::path& folder,
                                         int step) {
    BookmarkLines file{text};
    // The lines the sidebar shows, in order.
    std::vector<std::size_t> shown;
    std::optional<std::size_t> place;
    for (std::size_t i = 0; i < file.lines.size(); ++i) {
        if (const std::optional<std::filesystem::path> path = bookmark_folder(file.lines[i])) {
            if (!place && same_folder(*path, folder)) {
                place = shown.size();
            }
            shown.push_back(i);
        }
    }
    if (!place || (step < 0 && *place == 0) || (step > 0 && *place + 1 >= shown.size()) ||
        step == 0) {
        return std::nullopt;
    }
    const std::size_t other = step < 0 ? *place - 1 : *place + 1;
    std::swap(file.lines[shown[*place]], file.lines[shown[other]]);
    return file.text();
}

bool is_network_address(std::string_view text) {
    text = trim(text);
    const std::size_t sep = text.find("://");
    if (sep == std::string_view::npos) {
        return false;
    }
    const std::string scheme = ascii_lower(text.substr(0, sep));
    return is_network_scheme(scheme) || kNextcloud == scheme + "://";
}

std::optional<Place> network_place(std::string_view address) {
    std::string typed = escape_typed(trim(address));
    if (ascii_lower(typed).starts_with(kNextcloud)) {
        std::string_view rest = std::string_view{typed}.substr(kNextcloud.size());
        const std::string_view authority = rest.substr(0, rest.find('/'));
        std::string_view folder = rest.substr(authority.size());
        while (folder.ends_with('/')) {
            folder.remove_suffix(1);
        }
        const std::size_t at = authority.rfind('@');
        const std::string_view user = at == std::string_view::npos
                                          ? std::string_view{}
                                          : authority.substr(0, std::min(authority.find(':'), at));
        if (user.empty()) {
            return std::nullopt;
        }
        typed = std::format("davs://{}@{}{}/remote.php/dav/files/{}/", user,
                            authority.substr(at + 1), folder, user);
    }
    std::optional<ParsedNetworkBookmark> parsed = parse_network_bookmark_line(typed);
    if (!parsed || (parsed->scheme == "smb" && !parsed->has_path_segment)) {
        return std::nullopt;
    }
    Place place = place_of(std::move(*parsed));
    place.network.bookmarked = false;
    return place;
}

NetworkShareInfo network_share_info(std::string_view uri, std::string_view fallback_scheme,
                                    std::string_view fallback_host) {
    NetworkShareInfo info;
    std::string scheme = ascii_lower(fallback_scheme);
    std::string_view rest;
    if (const std::size_t sep = uri.find("://"); sep != std::string_view::npos) {
        if (scheme.empty()) {
            scheme = ascii_lower(uri.substr(0, sep));
        }
        rest = uri.substr(sep + 3);
    }
    if (const std::size_t q = rest.find_first_of("?#"); q != std::string_view::npos) {
        rest = rest.substr(0, q);
    }
    const std::size_t slash = rest.find('/');
    const std::string_view authority =
        slash == std::string_view::npos ? rest : rest.substr(0, slash);
    const std::string_view raw_path =
        slash == std::string_view::npos ? std::string_view{} : rest.substr(slash);

    std::string_view hostport = authority;
    if (const std::size_t at = authority.rfind('@'); at != std::string_view::npos) {
        const std::string_view userinfo = authority.substr(0, at);
        hostport = authority.substr(at + 1);
        const std::size_t colon = userinfo.find(':');
        const std::string_view raw_user =
            colon == std::string_view::npos ? userinfo : userinfo.substr(0, colon);
        info.user = percent_decode(raw_user);
    }

    if (!hostport.empty() && hostport.front() == '[') {
        const std::size_t close = hostport.find(']');
        info.host =
            std::string{close == std::string_view::npos ? hostport : hostport.substr(0, close + 1)};
    } else {
        const std::size_t colon = hostport.find(':');
        const std::string_view raw_host =
            colon == std::string_view::npos ? hostport : hostport.substr(0, colon);
        info.host = percent_decode(raw_host);
    }
    if (info.host.empty() && !fallback_host.empty()) {
        info.host = percent_decode(fallback_host);
    }

    const std::string decoded_path = percent_decode(raw_path);
    constexpr std::string_view kNextcloudMarker = "/remote.php/dav/files/";
    const std::size_t nc_pos = decoded_path.find(kNextcloudMarker);
    const bool is_nextcloud = (scheme == "dav" || scheme == "davs" || scheme == "nextcloud") &&
                              nc_pos != std::string::npos;

    if (is_nextcloud) {
        info.kind = "Nextcloud";
        const std::string_view after =
            std::string_view{decoded_path}.substr(nc_pos + kNextcloudMarker.size());
        const std::size_t user_end = after.find('/');
        const std::string_view nc_user =
            user_end == std::string_view::npos ? after : after.substr(0, user_end);
        if (info.user.empty() && !nc_user.empty()) {
            info.user = std::string{nc_user};
        }
        if (user_end != std::string_view::npos) {
            std::string_view sub = after.substr(user_end + 1);
            while (sub.ends_with('/')) {
                sub.remove_suffix(1);
            }
            info.folder = std::string{sub};
        }
    } else {
        if (scheme == "dav" || scheme == "davs") {
            info.kind = "WebDAV";
        } else if (scheme == "smb") {
            info.kind = "Samba";
        } else if (scheme == "sftp" || scheme == "ssh") {
            info.kind = "SFTP";
        } else if (scheme == "ftp" || scheme == "ftps" || scheme == "ftpis") {
            info.kind = "FTP";
        }
        std::string_view sub = decoded_path;
        while (sub.starts_with('/')) {
            sub.remove_prefix(1);
        }
        while (sub.ends_with('/')) {
            sub.remove_suffix(1);
        }
        info.folder = std::string{sub};
    }
    return info;
}

bool same_network_address(std::string_view a, std::string_view b) {
    const std::string key = network_bookmark_key(a);
    return !key.empty() && key == network_bookmark_key(b);
}

std::optional<std::string> network_address_of(std::string_view mountinfo,
                                              const std::filesystem::path& folder) {
    const std::filesystem::path normal = folder.lexically_normal();
    for (const MountEntry& mount : every_mount(mountinfo)) {
        if (mount.type != "fuse.gvfsd-fuse") {
            continue;
        }
        const std::filesystem::path inside = normal.lexically_relative(mount.point);
        if (inside.empty() || inside == "." || *inside.begin() == "..") {
            continue;
        }
        std::optional<std::string> address = address_of_mount(inside.begin()->native());
        if (address) {
            *address += escape_path(inside.lexically_relative(*inside.begin()));
        }
        return address;
    }
    return std::nullopt;
}

std::optional<std::string> add_network_bookmark(std::string_view text, std::string_view uri) {
    const std::string key = network_bookmark_key(uri);
    if (key.empty() || std::ranges::any_of(parse_network_bookmarks(text), [&](const Place& place) {
            return network_bookmark_key(place.network.uri) == key;
        })) {
        return std::nullopt;
    }
    std::string out{text};
    if (!out.empty() && out.back() != '\n') {
        out += '\n';
    }
    out += uri;
    out += '\n';
    return out;
}

std::optional<std::string> remove_network_bookmark(std::string_view text, std::string_view uri) {
    const std::string target_key = network_bookmark_key(uri);
    if (target_key.empty()) {
        return std::nullopt;
    }
    std::string out;
    bool removed = false;
    while (!text.empty()) {
        const std::size_t end = std::min(text.find('\n'), text.size());
        const std::string_view line = text.substr(0, std::min(end + 1, text.size()));
        const std::optional<ParsedNetworkBookmark> parsed =
            parse_network_bookmark_line(text.substr(0, end));
        if (parsed && parsed->key == target_key) {
            removed = true;
        } else {
            out += line;
        }
        text.remove_prefix(line.size());
    }
    if (!removed) {
        return std::nullopt;
    }
    return out;
}

std::optional<std::string> rename_network_bookmark(std::string_view text, std::string_view uri,
                                                   std::string_view label) {
    const std::string target_key = network_bookmark_key(uri);
    if (target_key.empty()) {
        return std::nullopt;
    }
    BookmarkLines file{text};
    std::optional<std::size_t> at;
    std::string default_label;
    for (std::size_t i = 0; i < file.lines.size(); ++i) {
        if (const std::optional<ParsedNetworkBookmark> parsed =
                parse_network_bookmark_line(file.lines[i]);
            parsed && parsed->key == target_key) {
            at = i;
            default_label = parsed->default_label;
            break;
        }
    }
    if (!at) {
        return std::nullopt;
    }
    std::string& line = file.lines[*at];
    std::string raw_uri{split_bookmark(line).first};
    std::string clean;
    for (const char c : trim(label)) {
        clean += c == '\n' || c == '\r' || c == '\t' ? ' ' : c;
    }
    if (!clean.empty() && clean != default_label) {
        raw_uri += ' ';
        raw_uri += clean;
    }
    line = std::move(raw_uri);
    return file.text();
}

std::optional<std::string> move_network_bookmark(std::string_view text, std::string_view uri,
                                                 int step) {
    const std::string target_key = network_bookmark_key(uri);
    if (target_key.empty() || step == 0) {
        return std::nullopt;
    }
    BookmarkLines file{text};
    std::vector<std::size_t> shown;
    std::set<std::string> seen;
    std::optional<std::size_t> place;
    for (std::size_t i = 0; i < file.lines.size(); ++i) {
        const std::optional<ParsedNetworkBookmark> parsed =
            parse_network_bookmark_line(file.lines[i]);
        if (!parsed || !seen.insert(parsed->key).second) {
            continue;
        }
        if (!place && parsed->key == target_key) {
            place = shown.size();
        }
        shown.push_back(i);
    }
    if (!place || (step < 0 && *place == 0) || (step > 0 && *place + 1 >= shown.size())) {
        return std::nullopt;
    }
    const std::size_t other = step < 0 ? *place - 1 : *place + 1;
    std::swap(file.lines[shown[*place]], file.lines[shown[other]]);
    return file.text();
}

namespace {

std::string_view normalize_mount_path(std::string_view path) {
    while (path.size() > 1 && path.ends_with('/')) {
        path.remove_suffix(1);
    }
    return path;
}

std::optional<std::string_view> mount_option(std::string_view options, std::string_view name) {
    while (!options.empty()) {
        const std::size_t end = options.find(',');
        const std::string_view item = options.substr(0, end);
        const std::size_t equal = item.find('=');
        if (item.substr(0, equal) == name) {
            return equal == std::string_view::npos ? std::string_view{} : item.substr(equal + 1);
        }
        if (end == std::string_view::npos) {
            break;
        }
        options.remove_prefix(end + 1);
    }
    return std::nullopt;
}

struct MountHints {
    bool show{false};
    bool hide{false};
    std::string name;
};

void read_gvfs_hints(std::string_view options, MountHints& hints) {
    if (mount_option(options, "x-gvfs-show")) {
        hints.show = true;
    }
    if (mount_option(options, "x-gvfs-hide")) {
        hints.hide = true;
    }
    if (const std::optional<std::string_view> value = mount_option(options, "x-gvfs-name");
        value && !value->empty()) {
        hints.name = percent_decode(*value);
    }
}

// An fstab line's first four fields: fs_spec fs_file fs_vfstype fs_mntops, separated by spaces
// or tabs; nullopt for a comment, a blank line or one with fewer.
std::optional<std::array<std::string_view, 4>> fstab_fields(std::string_view line) {
    line = trim(line);
    if (line.empty() || line.front() == '#') {
        return std::nullopt;
    }
    std::array<std::string_view, 4> fields{};
    std::size_t count = 0;
    std::size_t pos = 0;
    while (pos < line.size() && count < fields.size()) {
        const std::size_t start = line.find_first_not_of(" \t", pos);
        if (start == std::string_view::npos) {
            break;
        }
        const std::size_t end = line.find_first_of(" \t", start);
        fields.at(count++) =
            line.substr(start, end == std::string_view::npos ? line.size() - start : end - start);
        if (end == std::string_view::npos) {
            break;
        }
        pos = end;
    }
    if (count < 3) {  // the options may be left out: "defaults"
        return std::nullopt;
    }
    return fields;
}

// Reads x-gvfs-* options keyed by normalized mount point from /etc/fstab.
std::vector<std::pair<std::string, MountHints>> parse_fstab_hints(std::string_view fstab) {
    std::vector<std::pair<std::string, MountHints>> out;
    for_each_line(fstab, [&](std::string_view line) {
        const std::optional<std::array<std::string_view, 4>> fields = fstab_fields(line);
        if (!fields) {
            return;
        }
        const std::string point = octal_decode((*fields)[1]);
        if (point.empty() || point.front() != '/') {
            return;
        }
        MountHints hints;
        read_gvfs_hints((*fields)[3], hints);
        if (hints.show || hints.hide || !hints.name.empty()) {
            const std::string key{normalize_mount_path(point)};
            out.emplace_back(key, std::move(hints));
        }
    });
    return out;
}

}  // namespace

std::vector<FstabMount> fstab_mounts(std::string_view fstab) {
    std::vector<FstabMount> out;
    for_each_line(fstab, [&](std::string_view line) {
        // Swap is no folder, and what lives in memory is gone at the next boot anyway: only disks
        // and shares, whose files must not land beneath them.
        static constexpr std::array<std::string_view, 18> kNotDisks{
            "swap",     "ignore",   "tmpfs",  "ramfs",   "proc",       "sysfs",
            "devtmpfs", "devpts",   "cgroup", "cgroup2", "securityfs", "debugfs",
            "tracefs",  "efivarfs", "bpf",    "mqueue",  "hugetlbfs",  "configfs"};
        const std::optional<std::array<std::string_view, 4>> fields = fstab_fields(line);
        if (!fields || std::ranges::find(kNotDisks, (*fields)[2]) != kNotDisks.end()) {
            return;
        }
        std::filesystem::path point =
            std::filesystem::path{octal_decode((*fields)[1])}.lexically_normal();
        if (!point.has_filename()) {
            point = point.parent_path();  // "/mnt/nas/"
        }
        if (!point.is_absolute() || point == point.root_path()) {
            return;
        }
        out.push_back({.source = octal_decode((*fields)[0]),
                       .point = std::move(point),
                       .type = std::string{(*fields)[2]}});
    });
    return out;
}

namespace {

struct SystemdMountsState {
    std::mutex mutex;
    std::uint64_t generation{0};
    std::shared_ptr<const std::vector<FstabMount>> mounts{
        std::make_shared<const std::vector<FstabMount>>()};
};

SystemdMountsState& systemd_mounts_state() {
    static SystemdMountsState state;
    return state;
}

std::pair<std::uint64_t, std::shared_ptr<const std::vector<FstabMount>>> systemd_mounts_snapshot() {
    SystemdMountsState& state = systemd_mounts_state();
    const std::scoped_lock lock{state.mutex};
    return {state.generation, state.mounts};
}

// inner is outer or a folder under it, by name.
bool inside(const std::filesystem::path& inner, const std::filesystem::path& outer) {
    const std::filesystem::path rest = inner.lexically_relative(outer);
    return !rest.empty() && *rest.begin() != "..";
}

// The fstab file's and systemd snapshot's mounts at folder (its links resolved) or above it,
// mostly none, the deepest first: a share mounted in another names the one a folder is on. With
// each, its point with the links of the folders above it resolved, as folder's are (/mnt a link
// to var/mnt). Every folder listed asks, so the file is read again only when it or the systemd
// snapshot changed, and outside the lock. fstab entries take precedence when both name the same
// point.
std::vector<std::pair<FstabMount, std::filesystem::path>> configured_mounts_above(
    const std::filesystem::path& fstab, bool use_fstab, std::uint64_t systemd_generation,
    const std::vector<FstabMount>& systemd_snapshot, const std::filesystem::path& folder) {
    struct Read {
        bool initialized{false};
        bool has_fstab{false};
        std::filesystem::path file;
        ino_t inode{0};
        timespec changed{};  // the inode's change time: a file renamed over it, its mtime kept
        timespec modified{};
        off_t size{-1};
        std::uint64_t systemd_generation{0};
        std::vector<std::pair<FstabMount, std::filesystem::path>> mounts;
    };

    static std::mutex mutex;
    static Read read;

    std::vector<std::pair<FstabMount, std::filesystem::path>> above;
    struct stat info{};
    const bool has_fstab = use_fstab && stat(fstab.c_str(), &info) == 0;
    if (!has_fstab && systemd_snapshot.empty()) {
        return above;
    }
    const auto same = [](timespec a, timespec b) {
        return a.tv_sec == b.tv_sec && a.tv_nsec == b.tv_nsec;
    };
    const auto current = [&] {
        if (!read.initialized || read.systemd_generation != systemd_generation ||
            read.has_fstab != has_fstab) {
            return false;
        }
        if (!has_fstab) {
            return true;
        }
        return read.file == fstab && read.inode == info.st_ino && read.size == info.st_size &&
               same(read.changed, info.st_ctim) && same(read.modified, info.st_mtim);
    };
    {
        const std::scoped_lock lock{mutex};
        if (current()) {
            for (const auto& [mount, resolved] : read.mounts) {
                if (inside(folder, resolved) || inside(folder, mount.point)) {
                    above.emplace_back(mount, resolved);
                }
            }
            return above;
        }
    }

    Read made{.initialized = true,
              .has_fstab = has_fstab,
              .file = has_fstab ? fstab : std::filesystem::path{},
              .inode = has_fstab ? info.st_ino : ino_t{0},
              .changed = has_fstab ? info.st_ctim : timespec{},
              .modified = has_fstab ? info.st_mtim : timespec{},
              .size = has_fstab ? info.st_size : off_t{-1},
              .systemd_generation = systemd_generation,
              .mounts = {}};

    struct Candidate {
        FstabMount mount;
        bool from_fstab{false};
    };

    std::vector<Candidate> candidates;
    std::set<std::filesystem::path> seen_points;
    if (has_fstab) {
        std::vector<FstabMount> from_file =
            fstab_mounts(core::read_text_file(fstab, 1U << 20U).text);
        candidates.reserve(from_file.size() + systemd_snapshot.size());
        for (FstabMount& mount : from_file) {
            seen_points.insert(mount.point);
            candidates.push_back({.mount = std::move(mount), .from_fstab = true});
        }
    } else {
        candidates.reserve(systemd_snapshot.size());
    }
    for (const FstabMount& mount : systemd_snapshot) {
        if (seen_points.insert(mount.point).second) {
            candidates.push_back({.mount = mount, .from_fstab = false});
        }
    }

    const auto depth = [](const std::filesystem::path& path) {
        return std::distance(path.begin(), path.end());
    };
    std::ranges::sort(candidates, [&](const Candidate& a, const Candidate& b) {
        const auto da = depth(a.mount.point);
        const auto db = depth(b.mount.point);
        if (da != db) {
            return da < db;
        }
        return a.from_fstab && !b.from_fstab;
    });

    struct ResolvedEntry {
        FstabMount mount;
        std::filesystem::path resolved;
        std::vector<std::filesystem::path> aliases;
        bool from_fstab{false};
    };

    std::vector<ResolvedEntry> resolved_entries;
    resolved_entries.reserve(candidates.size());
    for (Candidate& candidate : candidates) {
        // One in a network share follows the share's resolved point: nothing in it is looked at,
        // as a share that does not answer would hang the worker. On a disk, links between the two
        // are resolved as mount(8) does.
        std::filesystem::path resolved;
        for (const ResolvedEntry& other : resolved_entries | std::views::reverse) {
            if (!is_network_fs_type(other.mount.type)) {
                continue;
            }
            if (candidate.mount.point != other.resolved &&
                inside(candidate.mount.point, other.resolved)) {
                resolved =
                    other.resolved / candidate.mount.point.lexically_relative(other.resolved);
                break;
            }
            for (const std::filesystem::path& at : other.aliases) {
                if (candidate.mount.point != at && inside(candidate.mount.point, at)) {
                    resolved = other.resolved / candidate.mount.point.lexically_relative(at);
                    break;
                }
            }
            if (!resolved.empty()) {
                break;
            }
        }
        if (resolved.empty()) {
            std::error_code error;
            const std::filesystem::path parent =
                std::filesystem::weakly_canonical(candidate.mount.point.parent_path(), error);
            resolved = error ? candidate.mount.point
                             : (parent / candidate.mount.point.filename()).lexically_normal();
        }
        const auto existing =
            std::ranges::find(resolved_entries, resolved, &ResolvedEntry::resolved);
        if (existing != resolved_entries.end()) {
            if (std::ranges::find(existing->aliases, candidate.mount.point) ==
                existing->aliases.end()) {
                existing->aliases.push_back(candidate.mount.point);
            }
            if (candidate.from_fstab && !existing->from_fstab) {
                existing->mount = std::move(candidate.mount);
                existing->from_fstab = true;
            }
            continue;
        }
        std::filesystem::path alias = candidate.mount.point;
        resolved_entries.push_back({.mount = std::move(candidate.mount),
                                    .resolved = std::move(resolved),
                                    .aliases = {std::move(alias)},
                                    .from_fstab = candidate.from_fstab});
    }

    made.mounts.reserve(resolved_entries.size());
    for (ResolvedEntry& entry : resolved_entries) {
        made.mounts.emplace_back(std::move(entry.mount), std::move(entry.resolved));
    }
    std::ranges::sort(made.mounts, [](const auto& a, const auto& b) {
        return std::distance(a.second.begin(), a.second.end()) >
               std::distance(b.second.begin(), b.second.end());
    });
    for (const auto& [mount, resolved] : made.mounts) {
        if (inside(folder, resolved) || inside(folder, mount.point)) {
            above.emplace_back(mount, resolved);
        }
    }
    const std::scoped_lock lock{mutex};
    if (!read.initialized || made.systemd_generation >= read.systemd_generation) {
        read = std::move(made);
    }
    return above;
}

// A file system is mounted at a folder from folder up to point, point left out: folder is on it,
// not on what is beneath point. The folders not there yet are passed over.
bool mounted_between(const std::filesystem::path& folder, const std::filesystem::path& point) {
    for (std::filesystem::path at = folder; at != point && inside(at, point);
         at = at.parent_path()) {
        if (is_mount_point_at(AT_FDCWD, at.string())) {
            return true;
        }
    }
    return false;
}

}  // namespace

void set_systemd_mounts(std::vector<FstabMount> mounts) {
    std::vector<FstabMount> clean;
    clean.reserve(mounts.size());
    for (FstabMount& mount : mounts) {
        std::filesystem::path point = mount.point.lexically_normal();
        if (!point.has_filename()) {
            point = point.parent_path();
        }
        if (!point.is_absolute() || point == point.root_path()) {
            continue;
        }
        mount.point = std::move(point);
        clean.push_back(std::move(mount));
    }
    auto published = std::make_shared<const std::vector<FstabMount>>(std::move(clean));
    SystemdMountsState& state = systemd_mounts_state();
    const std::scoped_lock lock{state.mutex};
    state.mounts = std::move(published);
    ++state.generation;
}

std::shared_ptr<const std::vector<FstabMount>> systemd_mounts() {
    SystemdMountsState& state = systemd_mounts_state();
    const std::scoped_lock lock{state.mutex};
    return state.mounts;
}

std::string unmounted_text(const FstabMount& mount) {
    return core::trf("{} is not mounted at {}: nothing was written there", mount.source,
                     mount.point.string());
}

std::optional<FstabMount> missing_mount(const std::filesystem::path& fstab,
                                        const std::filesystem::path& folder) {
    // A container's /etc/fstab is its image's: the container's mounts are made without it.
    static const bool contained =
        access("/run/.containerenv", F_OK) == 0 || access("/.dockerenv", F_OK) == 0;
    const bool use_fstab = !fstab.empty() && !(contained && fstab == kFstab);
    const auto [systemd_gen, systemd_snap] = systemd_mounts_snapshot();
    if (!use_fstab && systemd_snap->empty()) {
        return std::nullopt;
    }
    // As the kernel goes: through links (~/NAS to /mnt/nas), to a folder not there yet too.
    std::error_code error;
    std::filesystem::path resolved = std::filesystem::weakly_canonical(folder, error);
    if (error) {
        resolved = folder;
    }
    resolved = resolved.lexically_normal();
    if (!resolved.has_filename()) {
        resolved = resolved.parent_path();
    }
    for (auto& [mount, point] :
         configured_mounts_above(fstab, use_fstab, systemd_gen, *systemd_snap, resolved)) {
        // O_DIRECTORY sets off an automount waiting there, as listing it would (O_PATH alone
        // does not), and needs no right to read the folder. A point that cannot be opened has
        // nothing mounted either: what would be made under it lands beneath.
        const int fd = open(mount.point.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC);
        bool mounted = false;
        if (fd >= 0) {
            struct statfs info{};
            mounted = fstatfs(fd, &info) == 0 && info.f_type != AUTOFS_SUPER_MAGIC &&
                      is_mount_root(fd, AT_FDCWD, mount.point.string());
            close(fd);
        }
        if (!mounted && !mounted_between(resolved, inside(resolved, point) ? point : mount.point)) {
            return std::move(mount);
        }
    }
    return std::nullopt;
}

bool is_bind_mount(std::string_view root, std::string_view options) {
    const std::string_view normalized = normalize_mount_path(root);
    if (normalized == "/") {
        return false;
    }
    const std::optional<std::string_view> subvol = mount_option(options, "subvol");
    if (!subvol) {
        return true;
    }
    return normalize_mount_path(*subvol) != normalized;
}

std::vector<MountEntry> every_mount(std::string_view text) {
    std::vector<MountEntry> entries;
    while (!text.empty()) {
        const std::size_t end = text.find('\n');
        const std::string_view full = text.substr(0, end);
        text = end == std::string_view::npos ? std::string_view{} : text.substr(end + 1);
        std::string_view line = full;
        for (int field = 0; field < 4 && !line.empty(); ++field) {
            const std::size_t space = line.find(' ');
            line = space == std::string_view::npos ? std::string_view{} : line.substr(space + 1);
        }
        const std::string_view point = line.substr(0, line.find(' '));
        if (!point.starts_with('/')) {
            continue;
        }
        std::string type;
        if (const std::size_t dash = full.find(" - "); dash != std::string_view::npos) {
            const std::string_view after = full.substr(dash + 3);
            type = std::string{after.substr(0, after.find(' '))};
        }
        entries.push_back({.point = octal_decode(point), .type = std::move(type)});
    }
    return entries;
}

std::vector<std::filesystem::path> every_mount_point(std::string_view text) {
    std::vector<MountEntry> mounts = every_mount(text);
    std::vector<std::filesystem::path> points;
    points.reserve(mounts.size());
    for (MountEntry& mount : mounts) {
        points.push_back(std::move(mount.point));
    }
    return points;
}

std::vector<std::filesystem::path> mounts_within(const std::filesystem::path& path,
                                                 std::span<const std::filesystem::path> points) {
    std::vector<std::filesystem::path> found;
    for (const std::filesystem::path& point : points) {
        const std::filesystem::path inside = point.lexically_relative(path);
        if (!inside.empty() && *inside.begin() != "..") {
            found.push_back(point);
        }
    }
    return found;
}

bool is_mount_root(int fd, int parent, const std::string& name) {
    struct statx info{};
    if (statx(fd, "", AT_EMPTY_PATH, STATX_TYPE, &info) == 0 &&
        (info.stx_attributes_mask & STATX_ATTR_MOUNT_ROOT) != 0) {
        return (info.stx_attributes & STATX_ATTR_MOUNT_ROOT) != 0;
    }
    struct stat here{};
    struct stat above{};
    const bool parent_known =
        parent == AT_FDCWD ? stat(std::filesystem::path{name}.parent_path().c_str(), &above) == 0
                           : fstat(parent, &above) == 0;
    return !parent_known || fstat(fd, &here) != 0 || here.st_dev != above.st_dev;
}

bool is_mount_point_at(int parent, const std::string& name) {
    const int fd = openat(parent, name.c_str(), O_PATH | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        return false;  // nothing there
    }
    const bool mounted = is_mount_root(fd, parent, name);
    close(fd);
    return mounted;
}

std::vector<Place> parse_mounts(std::string_view text, std::string_view fstab) {
    const std::vector<std::pair<std::string, MountHints>> fstab_hints = parse_fstab_hints(fstab);
    std::vector<Place> places;
    for_each_line(text, [&](std::string_view line) {
        // "36 25 8:1 / /run/media/me/DATA rw,noatime - ext4 /dev/sda1 rw"
        std::array<std::string_view, 6> fields{};
        std::size_t pos = 0;
        for (std::size_t i = 0; i < fields.size(); ++i) {
            if (pos >= line.size()) {
                return;
            }
            const std::size_t end = std::min(line.find(' ', pos), line.size());
            fields[i] = line.substr(pos, end - pos);
            pos = end < line.size() ? end + 1 : line.size();
        }
        const std::string root = octal_decode(fields[3]);
        const std::string point = octal_decode(fields[4]);
        const std::string_view mount_opts = fields[5];
        std::string_view super_opts;
        if (const std::size_t dash = line.find(" - "); dash != std::string_view::npos) {
            const std::string_view after = line.substr(dash + 3);
            const std::size_t s1 = after.find(' ');
            if (s1 != std::string_view::npos) {
                const std::size_t s2 = after.find(' ', s1 + 1);
                if (s2 != std::string_view::npos) {
                    super_opts = after.substr(s2 + 1);
                }
            }
        }

        MountHints hints;
        const std::string_view norm_point = normalize_mount_path(point);
        for (const auto& [path, item] : fstab_hints) {
            if (path == norm_point) {
                hints = item;
            }
        }
        read_gvfs_hints(mount_opts, hints);
        read_gvfs_hints(super_opts, hints);

        if (hints.hide && !hints.show) {
            return;
        }
        const bool bind = is_bind_mount(root, super_opts);
        if (bind && !hints.show) {
            return;
        }
        const bool under = std::ranges::any_of(kMountRoots, [&](std::string_view prefix) {
            return point.size() > prefix.size() && point.starts_with(prefix);
        });
        if (!under && !(hints.show && norm_point != "/")) {
            return;
        }
        Place place{.section = Place::Section::drives,
                    .label = hints.name.empty() ? label_of(point) : hints.name,
                    .path = point,
                    .icon = "database",
                    .disk = {}};
        if (std::ranges::find(places, place) == places.end()) {  // mounted twice: listed once
            places.push_back(std::move(place));
        }
    });
    return places;
}

std::string read_proc_file(const std::filesystem::path& path) {
    std::string text;
    const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return text;
    }
    std::array<char, 4096> buffer{};
    for (;;) {
        const ssize_t length = read(fd, buffer.data(), buffer.size());
        if (length < 0 && errno == EINTR) {
            continue;
        }
        if (length <= 0) {
            break;
        }
        text.append(buffer.data(), static_cast<std::size_t>(length));
    }
    close(fd);
    return text;
}

std::filesystem::path templates_dir(const PlaceSources& sources) {
    const core::TextFile user_dirs = core::read_text_file(sources.config_home / "user-dirs.dirs");
    std::filesystem::path path = sources.home / "Templates";
    if (user_dirs.exists) {
        const std::vector<UserDir> dirs = parse_user_dirs(user_dirs.text, sources.home);
        const auto it = std::ranges::find(dirs, std::string_view{"TEMPLATES"}, &UserDir::key);
        if (it == dirs.end()) {
            return {};
        }
        path = it->path;
    }
    return is_folder(path) ? path : std::filesystem::path{};
}

std::vector<Place> load_places(const PlaceSources& sources) {
    const std::string mountinfo_text = read_proc_file(sources.mountinfo);
    const auto skip_stat = [&mountinfo_text](const std::filesystem::path& path) {
        const auto remote_or_auto = [&mountinfo_text](const std::filesystem::path& candidate) {
            const std::string type = mount_type_at(mountinfo_text, candidate);
            return type == "autofs" || is_remote_mount_type(type);
        };
        if (remote_or_auto(path)) {
            return true;
        }
        std::error_code error;
        const std::filesystem::path link = std::filesystem::read_symlink(path, error);
        if (!error && !link.empty()) {
            const std::filesystem::path target =
                link.is_absolute() ? link : (path.parent_path() / link);
            return remote_or_auto(target);
        }
        return false;
    };

    std::vector<Place> places;
    places.push_back({.section = Place::Section::places,
                      .label = core::translatable("Home"),
                      .path = sources.home,
                      .icon = "home",
                      .disk = {},
                      .key = "home"});

    const core::TextFile user_dirs = core::read_text_file(sources.config_home / "user-dirs.dirs");
    const std::vector<UserDir> dirs = parse_user_dirs(user_dirs.text, sources.home);
    for (const UserDirKind& kind : kUserDirs) {
        std::filesystem::path path;
        if (user_dirs.exists) {
            const auto it = std::ranges::find(dirs, kind.key, &UserDir::key);
            if (it == dirs.end()) {
                continue;
            }
            path = it->path;
        } else {
            path = sources.home / kind.name;
        }
        // An explicit user dir on a remote or automounted share is kept without stat()-ing it.
        if ((user_dirs.exists && skip_stat(path)) || is_folder(path)) {
            places.push_back({.section = Place::Section::places,
                              .label = label_of(path),
                              .path = path,
                              .icon = kind.icon,
                              .disk = {},
                              .key = std::string{kind.place}});
        }
    }
    places.push_back({.section = Place::Section::places,
                      .label = core::translatable("Trash"),
                      .path = trash_path(),
                      .icon = "trash",
                      .disk = {},
                      .key = "trash"});

    const std::string bookmarks_text =
        core::read_text_file(sources.config_home / "gtk-3.0" / "bookmarks").text;
    std::ranges::move(parse_bookmarks(bookmarks_text), std::back_inserter(places));
    std::ranges::move(parse_network_bookmarks(bookmarks_text), std::back_inserter(places));
    places.push_back({.section = Place::Section::drives,
                      .label = core::translatable("File system"),
                      .path = "/",
                      .icon = "server",
                      .disk = {},
                      .key = "filesystem"});
    const std::string fstab_text =
        sources.fstab.empty() ? std::string{} : core::read_text_file(sources.fstab).text;
    std::ranges::move(parse_mounts(mountinfo_text, fstab_text), std::back_inserter(places));
    return places;
}

namespace {

bool same_ignoring_case(std::string_view a, std::string_view b) {
    return std::ranges::equal(a, b, [](char x, char y) {
        const auto lower = [](char c) {
            return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
        };
        return lower(x) == lower(y);
    });
}

// "/mnt/data/" and "/mnt/data" alike.
std::filesystem::path without_end_slash(const std::filesystem::path& path) {
    std::filesystem::path normal = path.lexically_normal();
    if (normal.has_relative_path() && !normal.has_filename()) {
        normal = normal.parent_path();
    }
    return normal;
}

// A device named by a mount point (it starts with '/') or by its file system's UUID.
bool device_named(const Place& place, std::string_view name) {
    if (name.starts_with('/')) {
        return !place.path.empty() && without_end_slash(place.path) == without_end_slash(name);
    }
    return !place.disk.uuid.empty() && same_ignoring_case(place.disk.uuid, name);
}

bool named(const Place& place, std::string_view name) {
    if (!place.key.empty()) {
        // config.toml keeps the places' names in lower case, not the drives'; the file system
        // goes by its mount point too.
        return place.section == Place::Section::drives
                   ? same_ignoring_case(place.key, name) || device_named(place, name)
                   : place.key == name;
    }
    return place.section == Place::Section::drives && device_named(place, name);
}

bool named_in(const Place& place, const std::vector<std::string>& names) {
    return std::ranges::any_of(names,
                               [&place](const std::string& name) { return named(place, name); });
}

}  // namespace

bool names_place(const Place& place, std::string_view name) { return named(place, name); }

SidebarRules with_filesystem_in_drives(SidebarRules rules, bool order_shows) {
    constexpr std::string_view file_system{"filesystem"};
    const bool shown = std::erase(rules.places_order, file_system) > 0 && order_shows;
    if (std::erase(rules.places_hidden, file_system) > 0 && !shown &&
        std::ranges::find(rules.drives_hidden, file_system) == rules.drives_hidden.end()) {
        rules.drives_hidden.emplace_back(file_system);
    }
    return rules;
}

std::vector<Place> arrange_places(std::vector<Place> places, const SidebarRules& rules) {
    if (rules == SidebarRules{}) {
        return places;
    }
    std::vector<Place> out;
    out.reserve(places.size());
    auto first = places.begin();
    while (first != places.end()) {
        const Place::Section section = first->section;
        const auto last = std::find_if(first, places.end(), [section](const Place& place) {
            return place.section != section;
        });
        if (section == Place::Section::bookmarks || section == Place::Section::network) {
            std::move(first, last, std::back_inserter(out));
            first = last;
            continue;
        }
        const bool drives = section == Place::Section::drives;
        const std::vector<std::string>& order = drives ? rules.drives_order : rules.places_order;
        const std::vector<std::string>& hidden = drives ? rules.drives_hidden : rules.places_hidden;
        std::vector<Place> run(std::make_move_iterator(first), std::make_move_iterator(last));
        std::erase_if(run, [&](const Place& place) {
            return named_in(place, hidden) && !named_in(place, order);
        });
        for (const std::string& name : order) {
            // The ones it names to the end, each part in its order, then out.
            const auto named_here = std::ranges::stable_partition(
                run, [&name](const Place& place) { return !named(place, name); });
            std::ranges::move(named_here, std::back_inserter(out));
            run.erase(named_here.begin(), run.end());
        }
        std::ranges::move(run, std::back_inserter(out));
        first = last;
    }
    return out;
}

std::vector<std::string> sidebar_rule_notes(const SidebarRules& rules, const PlaceSources& sources,
                                            const std::filesystem::path& uuid_dir) {
    std::vector<std::string> notes;
    if (rules == SidebarRules{}) {
        return notes;
    }
    const std::vector<Place> places = load_places(sources);
    const auto place_notes = [&](std::string_view key, const std::vector<std::string>& names) {
        for (const std::string& name : names) {
            if (name == "filesystem") {
                notes.push_back(
                    std::format("sidebar.{}: 'filesystem' is in Drives since 0.14.2: "
                                "name it in sidebar.drives_{}",
                                key, key == "places_order" ? "order" : "hidden"));
            } else if (std::ranges::find(places, name, &Place::key) == places.end()) {
                notes.push_back(std::format("sidebar.{}: '{}' is not a folder here", key, name));
            }
        }
    };
    place_notes("places_order", rules.places_order);
    place_notes("places_hidden", rules.places_hidden);

    std::vector<std::string> uuids;
    std::error_code error;
    for (std::filesystem::directory_iterator it{uuid_dir, error}, end; !error && it != end;
         it.increment(error)) {
        const std::filesystem::directory_entry& entry = *it;
        uuids.push_back(entry.path().filename().string());
    }
    const auto drive_notes = [&](std::string_view key, const std::vector<std::string>& names) {
        for (const std::string& name : names) {
            if (std::ranges::any_of(places, [&name](const Place& place) {
                    return place.section == Place::Section::drives && !place.key.empty() &&
                           named(place, name);
                })) {
                continue;  // "filesystem"
            }
            if (!name.starts_with('/')) {
                if (name.starts_with("mtp://") || name.starts_with("gphoto2://") ||
                    name.starts_with("usb-mtp:")) {
                    continue;
                }
                if (std::ranges::none_of(uuids, [&name](const std::string& uuid) {
                        return same_ignoring_case(uuid, name);
                    })) {
                    notes.push_back(
                        std::format("sidebar.{}: '{}' is the UUID of no disk here now", key, name));
                }
                continue;
            }
            const std::string mount = without_end_slash(name).string() + '/';
            if (std::ranges::none_of(kMountRoots, [&mount](std::string_view root) {
                    return mount.starts_with(root);
                })) {
                notes.push_back(std::format(
                    "sidebar.{}: '{}' is not under /run/media, /media or /mnt, where the sidebar "
                    "lists mounts",
                    key, name));
            } else if (std::ranges::none_of(places, [&name](const Place& place) {
                           return place.section == Place::Section::drives &&
                                  device_named(place, name);
                       })) {
                notes.push_back(std::format("sidebar.{}: '{}' is not mounted now", key, name));
            }
        }
    };
    drive_notes("drives_order", rules.drives_order);
    drive_notes("drives_hidden", rules.drives_hidden);
    return notes;
}

PlacesWatcher::PlacesWatcher(core::EventLoop& loop, core::WorkerPool& pool, PlaceSources sources,
                             std::function<void()> changed)
    : loop_{loop},
      pool_{pool},
      sources_{std::move(sources)},
      changed_{std::move(changed)},
      // The mount table signals a mount or an unmount as a priority event (proc(5)).
      mountinfo_fd_{open(sources_.mountinfo.c_str(), O_RDONLY | O_CLOEXEC)} {
    if (mountinfo_fd_ >= 0) {
        mountinfo_source_ =
            loop_.add_fd(mountinfo_fd_, POLLPRI, [this](short /*revents*/) { reload(); });
    } else {
        log::warn("places: cannot open {}: {}", sources_.mountinfo.string(),
                  std::strerror(errno));  // NOLINT(concurrency-mt-unsafe)
    }
    watch_files();
    reload();
}

void PlacesWatcher::watch_files() {
    // Only folders that exist: the file watcher would create them.
    for (const std::filesystem::path& file :
         {sources_.config_home / "user-dirs.dirs", bookmarks_file(sources_)}) {
        if (!watched_.contains(file) && is_folder(file.parent_path())) {
            watched_.insert(file);
            files_.push_back(
                std::make_unique<core::FileWatcher>(loop_, file, [this] { reload(); }));
        }
    }
}

PlacesWatcher::~PlacesWatcher() {
    *alive_ = false;
    loop_.remove(mountinfo_source_);
    if (mountinfo_fd_ >= 0) {
        close(mountinfo_fd_);
    }
}

void PlacesWatcher::reload() {
    watch_files();
    if (loading_) {
        again_ = true;
        return;
    }
    loading_ = true;
    again_ = false;
    pool_.submit(
        core::Priority::visible,
        [sources = sources_](const core::CancelToken& /*token*/) { return load_places(sources); },
        [this, alive = alive_](std::vector<Place> places) {
            if (!*alive) {
                return;
            }
            loading_ = false;
            const bool different = !loaded_ || places != places_;
            loaded_ = true;
            if (different) {
                places_ = std::move(places);
                if (changed_) {
                    changed_();
                }
            }
            if (again_) {
                again_ = false;
                reload();
            }
        });
}

}  // namespace nordend::fs
