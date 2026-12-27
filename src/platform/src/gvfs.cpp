#include "nordend/platform/gvfs.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <format>
#include <map>
#include <span>
#include <string_view>
#include <sys/random.h>
#include <unistd.h>
#include <utility>

#include "nordend/core/i18n.hpp"
#include "nordend/core/log.hpp"
#include "nordend/core/utf8.hpp"
#include "nordend/platform/dbus/connection.hpp"
#include "nordend/platform/dbus/match.hpp"
#include "nordend/platform/dbus/names.hpp"
#include "nordend/platform/dbus/object_server.hpp"
#include "nordend/platform/dbus/reader.hpp"
#include "nordend/platform/dbus/writer.hpp"
#include "nordend/platform/dbus_loop.hpp"
#include "reconnect_backoff.hpp"

namespace nordend::platform {
namespace {

constexpr std::string_view kBusService = "org.freedesktop.DBus";
constexpr std::string_view kBusPath = "/org/freedesktop/DBus";
constexpr std::string_view kGvfsDaemon = "org.gtk.vfs.Daemon";
constexpr std::string_view kGvfsDaemonPath = "/org/gtk/vfs/Daemon";
constexpr std::string_view kMountTrackerPath = "/org/gtk/vfs/mounttracker";
constexpr std::string_view kMountTracker = "org.gtk.vfs.MountTracker";
constexpr std::string_view kMountIface = "org.gtk.vfs.Mount";
constexpr std::string_view kMountOperation = "org.gtk.vfs.MountOperation";
constexpr std::string_view kProgressIface = "org.gtk.vfs.Progress";
constexpr std::string_view kMountpointPrefix = "org.gtk.vfs.mountpoint_";
constexpr std::string_view kOpPathPrefix = "/org/nordend/gvfs/op_";
constexpr std::string_view kPushPathPrefix = "/org/nordend/gvfs/push_";

constexpr std::string_view kErrorAccessDenied = "org.freedesktop.DBus.Error.AccessDenied";
constexpr std::string_view kErrorInvalidArgs = "org.freedesktop.DBus.Error.InvalidArgs";
constexpr std::string_view kErrorFailed = "org.freedesktop.DBus.Error.Failed";

// Matches gvfs G_VFS_DBUS_MOUNT_TIMEOUT_MSECS (30 minutes) so our mount timer (which pauses
// during user prompts) controls expiration instead of Connection's shorter default call timeout.
constexpr std::chrono::milliseconds kDbusMountCallTimeout{std::chrono::minutes{30}};
// Long wire timeout so our stall and post-send finalize timers control Push expiration.
constexpr std::chrono::milliseconds kDbusPushCallTimeout{std::chrono::hours{24}};
constexpr std::size_t kMaxPushErrorBytes = 256;
constexpr std::uint8_t kMaxPushRestarts = 4;

constexpr std::size_t kMaxPendingVerifications = 8;
constexpr std::size_t kMaxGvfsNamesToCheck = 64;
constexpr std::chrono::seconds kRecentCancelWindow{5};
constexpr std::size_t kMaxRecentCancelled = 32;

constexpr std::string_view kGioErrorPrefix =
    "org.gtk.GDBus.UnmappedGError.Quark._g_2dio_2derror_2dquark.Code";
constexpr std::string_view kGSpawnErrorPrefix =
    "org.gtk.GDBus.UnmappedGError.Quark._g_2dexec_2derror_2dquark.Code";

bool is_control_byte(char ch) noexcept {
    const auto byte = static_cast<unsigned char>(ch);
    return byte < 0x20U || byte == 0x7FU;
}

bool has_control_bytes(std::string_view text) noexcept {
    return std::ranges::any_of(text, is_control_byte);
}

bool is_ascii_alpha(char ch) noexcept {
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z');
}

bool is_ascii_digit(char ch) noexcept { return ch >= '0' && ch <= '9'; }

bool is_ascii_alnum(char ch) noexcept { return is_ascii_alpha(ch) || is_ascii_digit(ch); }

std::string ascii_tolower(std::string_view text) {
    std::string out(text.size(), '\0');
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char ch = text[i];
        out[i] = (ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch - 'A' + 'a') : ch;
    }
    return out;
}

// Matches gvfs client/smburi.c normalize_smb_name(): fold full UTF-8 when valid, ASCII otherwise.
std::string normalize_smb_name(std::string_view name) {
    return core::valid_utf8(name) ? core::fold_utf8(name) : ascii_tolower(name);
}

int hex_digit(char ch) noexcept {
    if (ch >= '0' && ch <= '9') {
        return ch - '0';
    }
    if (ch >= 'a' && ch <= 'f') {
        return 10 + (ch - 'a');
    }
    if (ch >= 'A' && ch <= 'F') {
        return 10 + (ch - 'A');
    }
    return -1;
}

bool percent_decode(std::string_view raw, bool reject_slash, std::string& out) {
    out.clear();
    out.reserve(raw.size());
    for (std::size_t i = 0; i < raw.size(); ++i) {
        char ch = raw[i];
        if (ch == '%') {
            if (i + 2 >= raw.size()) {
                return false;
            }
            const int hi = hex_digit(raw[i + 1]);
            const int lo = hex_digit(raw[i + 2]);
            if (hi < 0 || lo < 0) {
                return false;
            }
            const auto decoded = static_cast<unsigned char>((hi << 4) | lo);
            ch = static_cast<char>(decoded);
            if (decoded == 0U || (reject_slash && ch == '/') || is_control_byte(ch)) {
                return false;
            }
            i += 2;
        } else if (is_control_byte(ch)) {
            return false;
        }
        out.push_back(ch);
    }
    return true;
}

bool parse_port(std::string_view text, std::uint16_t& out) noexcept {
    if (text.empty() || text.size() > 5) {
        return false;
    }
    std::uint32_t value = 0;
    for (const char ch : text) {
        if (!is_ascii_digit(ch)) {
            return false;
        }
        value = value * 10U + static_cast<std::uint32_t>(ch - '0');
        if (value > 65535U) {
            return false;
        }
    }
    if (value == 0U) {
        return false;
    }
    out = static_cast<std::uint16_t>(value);
    return true;
}

bool is_valid_ipv6_literal(std::string_view inside) noexcept {
    if (inside.empty() || inside.find(':') == std::string_view::npos) {
        return false;
    }
    return std::ranges::all_of(inside, [](char ch) {
        return is_ascii_alnum(ch) || ch == ':' || ch == '.' || ch == '%' || ch == '_' || ch == '-';
    });
}

std::string canonicalize_segments(std::span<const std::string> segments) {
    std::vector<std::string_view> stack;
    stack.reserve(segments.size());
    for (const std::string& seg : segments) {
        if (seg.empty() || seg == ".") {
            continue;
        }
        if (seg == "..") {
            if (!stack.empty()) {
                stack.pop_back();
            }
            continue;
        }
        stack.push_back(seg);
    }
    if (stack.empty()) {
        return "/";
    }
    std::string out;
    for (const std::string_view seg : stack) {
        out.push_back('/');
        out.append(seg);
    }
    return out;
}

std::string canonicalize_path_text(std::string_view raw) {
    std::vector<std::string> segments;
    for (std::size_t pos = 0; pos < raw.size();) {
        const std::size_t slash = raw.find('/', pos);
        const std::size_t end = slash == std::string_view::npos ? raw.size() : slash;
        if (end > pos) {
            segments.emplace_back(raw.substr(pos, end - pos));
        }
        if (slash == std::string_view::npos) {
            break;
        }
        pos = slash + 1;
    }
    return canonicalize_segments(segments);
}

std::string bytes_text(std::span<const std::byte> bytes) {
    const auto nul = std::ranges::find(bytes, std::byte{0});
    const auto len = static_cast<std::size_t>(nul - bytes.begin());
    std::string text(len, '\0');
    if (len > 0) {
        std::memcpy(text.data(), bytes.data(), len);
    }
    return text;
}

std::expected<void, dbus::Error> write_nul_bytes(dbus::Writer& writer, std::string_view text) {
    std::vector<std::byte> raw(text.size() + 1, std::byte{0});
    if (!text.empty()) {
        std::memcpy(raw.data(), text.data(), text.size());
    }
    return writer.bytes(raw);
}

std::string normalize_root_string(const std::filesystem::path& gvfs_root) {
    if (gvfs_root.empty() || !gvfs_root.is_absolute()) {
        return {};
    }
    std::string root = gvfs_root.lexically_normal().string();
    while (root.size() > 1 && root.back() == '/') {
        root.pop_back();
    }
    return (root == "/" || has_control_bytes(root)) ? std::string{} : root;
}

bool path_has_prefix(std::string_view full, std::string_view prefix) noexcept {
    if (prefix.empty() || prefix == "/") {
        return true;
    }
    return full.starts_with(prefix) && (full.size() == prefix.size() || full[prefix.size()] == '/');
}

bool mount_matches_spec(const GvfsMount& mount, const GvfsMountSpec& requested) noexcept {
    return mount.spec.items == requested.items &&
           path_has_prefix(requested.mount_prefix, mount.spec.mount_prefix);
}

// The user and domain may be missing from the bookmark: they are typed when signing in.
bool mount_matches_spec_relaxed(const GvfsMount& mount, const GvfsMountSpec& requested) noexcept {
    if (!path_has_prefix(requested.mount_prefix, mount.spec.mount_prefix)) {
        return false;
    }
    for (const auto& [k, v] : requested.items) {
        if (mount.spec.get(k) != v) {
            return false;
        }
    }
    for (const auto& [k, v] : mount.spec.items) {
        if (requested.get(k).empty() && k != "user" && k != "domain") {
            return false;
        }
    }
    return true;
}

std::filesystem::path resolve_mount_folder(const GvfsMount& mount,
                                           const GvfsMountSpec& requested_spec,
                                           std::string_view requested_path) {
    std::filesystem::path folder = mount.fuse_mountpoint;
    auto append_subpath = [&folder](std::string_view subpath) {
        const std::string canonical = canonicalize_path_text(subpath);
        const std::string_view view{canonical};
        for (std::size_t pos = 0; pos < view.size();) {
            const std::size_t slash = view.find('/', pos);
            const std::size_t end = slash == std::string_view::npos ? view.size() : slash;
            const std::string_view seg = view.substr(pos, end - pos);
            if (!seg.empty() && seg != "." && seg != "..") {
                folder /= seg;
            }
            if (slash == std::string_view::npos) {
                break;
            }
            pos = slash + 1;
        }
    };

    if (mount.spec.mount_prefix != requested_spec.mount_prefix &&
        path_has_prefix(requested_spec.mount_prefix, mount.spec.mount_prefix)) {
        const std::size_t prefix_len =
            mount.spec.mount_prefix == "/" ? 1 : mount.spec.mount_prefix.size();
        if (requested_spec.mount_prefix.size() > prefix_len) {
            append_subpath(requested_spec.mount_prefix.substr(prefix_len));
        }
    }
    if (!requested_path.empty() && requested_path != "/") {
        append_subpath(requested_path);
    }
    return folder;
}

std::string sanitize_remote_text(std::string_view text) {
    const std::size_t limit = std::min(text.size(), kMaxGvfsTextBytes);
    std::string out;
    out.reserve(limit);
    for (std::size_t i = 0; i < limit; ++i) {
        const char ch = text[i];
        if (!is_control_byte(ch) || ch == '\n' || ch == '\t') {
            out.push_back(ch);
        }
    }
    return out;
}

bool is_forbidden_error_codepoint(char32_t cp) noexcept {
    return (cp < 0x20U) || (cp >= 0x7FU && cp <= 0x9FU) || cp == 0x200EU || cp == 0x200FU ||
           (cp >= 0x202AU && cp <= 0x202EU) || (cp >= 0x2066U && cp <= 0x2069U);
}

// Single-line, bounded plain text from an untrusted server error.
std::string sanitize_push_error_text(std::string_view text) {
    std::string out;
    out.reserve(std::min(text.size(), kMaxPushErrorBytes));
    bool last_space = true;
    for (std::size_t at = 0; at < text.size();) {
        const std::size_t start = at;
        const char32_t cp = core::next_utf8_codepoint(text, at);
        if (cp > 0x10FFFFU) {
            continue;
        }
        if (cp == '\n' || cp == '\r' || cp == '\t' || cp == ' ') {
            if (!last_space && out.size() + 1 <= kMaxPushErrorBytes) {
                out.push_back(' ');
                last_space = true;
            }
            continue;
        }
        if (is_forbidden_error_codepoint(cp)) {
            continue;
        }
        const std::size_t len = at - start;
        if (out.size() + len > kMaxPushErrorBytes) {
            break;
        }
        out.append(text.data() + start, len);
        last_space = false;
    }
    while (!out.empty() && out.back() == ' ') {
        out.pop_back();
    }
    return out;
}

bool is_safe_temp_part(const std::filesystem::path& part_path,
                       const std::filesystem::path& mount_point) {
    if (part_path.empty() || mount_point.empty() || !part_path.is_absolute() ||
        !mount_point.is_absolute()) {
        return false;
    }
    const std::string filename = part_path.filename().string();
    if (!filename.starts_with(".nordend-part-")) {
        return false;
    }
    const std::filesystem::path rel = part_path.lexically_relative(mount_point);
    if (rel.empty() || rel == ".") {
        return false;
    }
    return std::ranges::none_of(rel,
                                [](const std::filesystem::path& comp) { return comp == ".."; });
}

bool has_prefixed_code(std::string_view error_name, std::string_view prefix,
                       std::string_view code) noexcept {
    return error_name.starts_with(prefix) && error_name.substr(prefix.size()) == code;
}

bool has_gio_code(std::string_view error_name, std::string_view code) noexcept {
    return has_prefixed_code(error_name, kGioErrorPrefix, code);
}

bool is_service_unavailable(const dbus::CallError& error) noexcept {
    return error.kind == dbus::CallErrorKind::remote &&
           (error.name.ends_with(".ServiceUnknown") || error.name.ends_with(".NameHasNoOwner") ||
            error.name.ends_with(".Spawn.ServiceNotFound") ||
            error.name.ends_with(".Spawn.ExecFailed") ||
            error.name.ends_with(".Spawn.ChildExited"));
}

bool is_already_mounted(const dbus::CallError& error) noexcept {
    return error.kind == dbus::CallErrorKind::remote &&
           (has_gio_code(error.name, "17") || error.name.ends_with(".AlreadyMounted"));
}

bool is_not_mounted_or_gone(const dbus::CallError& error) noexcept {
    return error.kind == dbus::CallErrorKind::remote &&
           (has_gio_code(error.name, "16") || error.name.ends_with(".NotMounted") ||
            error.name.ends_with(".UnknownObject") || error.name.ends_with(".UnknownMethod") ||
            error.name.ends_with(".NameHasNoOwner") || error.name.ends_with(".ServiceUnknown"));
}

std::string protocol_label(const GvfsMountSpec& spec) {
    const std::string_view type = spec.type();
    if (type == "smb-share" || type == "smb-server") {
        return "smb";
    }
    return type.empty() ? std::string{"gvfs"} : std::string{type};
}

GvfsError classify_mount_error(const dbus::CallError& error, const GvfsMountSpec& spec) {
    if (error.kind == dbus::CallErrorKind::timeout) {
        return {GvfsErrorKind::timeout, core::tr("Server did not respond")};
    }
    if (error.kind == dbus::CallErrorKind::disconnected || is_service_unavailable(error)) {
        return {GvfsErrorKind::no_gvfs, core::tr("gvfs is not available")};
    }
    if (error.kind != dbus::CallErrorKind::remote) {
        return {GvfsErrorKind::other, error.message.empty() ? std::string{"D-Bus error"}
                                                            : sanitize_remote_text(error.message)};
    }
    if (is_busy_error(error)) {
        return {GvfsErrorKind::busy, core::tr("in use")};
    }
    const std::string_view spec_type = spec.type();
    if (spec_type == "mtp" &&
        (has_gio_code(error.name, "39") ||
         (has_gio_code(error.name, "0") &&
          (error.message.contains("Unable to open MTP device") || error.message.contains("busy") ||
           error.message.contains("in use") || error.message.contains("claim"))))) {
        return {GvfsErrorKind::busy, core::tr("in use")};
    }
    if (spec_type == "gphoto2" && has_gio_code(error.name, "0") &&
        (error.message.contains(": -53:") || error.message.contains(": -60:") ||
         error.message.contains("Could not claim") || error.message.contains("Could not lock"))) {
        return {GvfsErrorKind::busy, core::tr("in use")};
    }
    // daemon/mount.c returns G_IO_ERROR_NOT_MOUNTED ("Location is not mountable") when no .mount
    // file matches the spec type; missing backend binaries surface as G_SPAWN_ERROR_NOENT (8).
    if (has_gio_code(error.name, "16") || has_prefixed_code(error.name, kGSpawnErrorPrefix, "8")) {
        return {GvfsErrorKind::no_backend,
                core::trf("gvfs backend for {} is not installed", protocol_label(spec))};
    }
    if (has_gio_code(error.name, "19") || has_gio_code(error.name, "30") ||
        error.name.ends_with(".Cancelled")) {
        return {GvfsErrorKind::cancelled, core::tr("Cancelled")};
    }
    if (has_gio_code(error.name, "24") || error.name.ends_with(".TimedOut")) {
        return {GvfsErrorKind::timeout, core::tr("Server did not respond")};
    }
    if (has_gio_code(error.name, "14") || error.name.ends_with(".PermissionDenied") ||
        error.name.ends_with(".AccessDenied") ||
        (has_gio_code(error.name, "0") && (error.message.contains("Permission denied") ||
                                           error.message.contains("Access denied")))) {
        return {GvfsErrorKind::auth_failed, core::tr("Authentication failed")};
    }
    const std::string text = sanitize_remote_text(error.message);
    return {GvfsErrorKind::other, text.empty() ? error.name : text};
}

GvfsError classify_unmount_error(const dbus::CallError& error) {
    if (is_busy_error(error)) {
        return {GvfsErrorKind::busy, core::tr("in use")};
    }
    if (error.kind == dbus::CallErrorKind::timeout) {
        return {GvfsErrorKind::timeout, core::tr("Server did not respond")};
    }
    if (error.kind == dbus::CallErrorKind::disconnected) {
        return {GvfsErrorKind::no_gvfs, core::tr("gvfs is not available")};
    }
    const std::string text = sanitize_remote_text(error.message);
    return {GvfsErrorKind::other, text.empty() ? error.name : text};
}

GvfsError classify_push_error(const dbus::CallError& error) {
    if (error.kind == dbus::CallErrorKind::timeout) {
        return {GvfsErrorKind::timeout, core::tr("Server did not respond")};
    }
    if (error.kind == dbus::CallErrorKind::disconnected || is_service_unavailable(error) ||
        error.name.ends_with(".NoReply") || has_gio_code(error.name, "16") ||
        has_gio_code(error.name, "44") || has_gio_code(error.name, "45")) {
        return {GvfsErrorKind::no_gvfs, core::tr("Lost connection to the server")};
    }
    if (error.kind != dbus::CallErrorKind::remote) {
        const std::string text = sanitize_push_error_text(error.message);
        return {GvfsErrorKind::other, text.empty() ? std::string{core::tr("Upload failed")} : text};
    }
    if (has_gio_code(error.name, "15") || error.name.ends_with(".NotSupported") ||
        error.name.ends_with(".UnknownMethod")) {
        return {GvfsErrorKind::not_supported, core::tr("Operation not supported")};
    }
    if (has_gio_code(error.name, "12") || error.name.ends_with(".NoSpace")) {
        return {GvfsErrorKind::other, core::tr("No space left on the server")};
    }
    if (has_gio_code(error.name, "14") || has_gio_code(error.name, "21") ||
        error.name.ends_with(".PermissionDenied") || error.name.ends_with(".AccessDenied")) {
        return {GvfsErrorKind::auth_failed, core::tr("Permission denied")};
    }
    if (has_gio_code(error.name, "2") || error.name.ends_with(".Exists")) {
        return {GvfsErrorKind::exists, core::tr("Target file already exists")};
    }
    if (has_gio_code(error.name, "1") || error.name.ends_with(".NotFound")) {
        return {GvfsErrorKind::other, core::tr("Destination folder not found")};
    }
    if (has_gio_code(error.name, "24") || error.name.ends_with(".TimedOut")) {
        return {GvfsErrorKind::timeout, core::tr("Server did not respond")};
    }
    if (has_gio_code(error.name, "19") || error.name.ends_with(".Cancelled")) {
        return {GvfsErrorKind::cancelled, core::tr("Cancelled")};
    }
    const std::string text = sanitize_push_error_text(error.message);
    return {GvfsErrorKind::other, text.empty() ? std::string{core::tr("Upload failed")} : text};
}

std::expected<std::string, dbus::Error> make_random_path(std::string_view prefix) {
    std::array<unsigned char, 16> bytes{};
    for (std::size_t filled = 0; filled < bytes.size();) {
        const ssize_t got = ::getrandom(bytes.data() + filled, bytes.size() - filled, 0);
        if (got < 0) {
            if (errno == EINTR) {
                continue;
            }
            return std::unexpected(dbus::Error{"getrandom failed"});
        }
        filled += static_cast<std::size_t>(got);
    }
    constexpr std::string_view kHex = "0123456789abcdef";
    std::string path;
    path.reserve(prefix.size() + (bytes.size() * 2));
    path.append(prefix);
    for (const unsigned char byte : bytes) {
        path.push_back(kHex.at((byte >> 4U) & 0x0FU));
        path.push_back(kHex.at(byte & 0x0FU));
    }
    return path;
}

std::expected<std::string, dbus::Error> make_random_op_path() {
    return make_random_path(kOpPathPrefix);
}

template <class T>
void take_if(const std::expected<T, dbus::Error>& value, T& dst) noexcept {
    if (value) {
        dst = *value;
    }
}

// Reads one `(sossssssbay(aya{sv})ay)` struct. Wire errors propagate through Reader's sticky error;
// valid wire data that fails semantic/security checks sets accepted = false.
std::expected<ParsedGvfsMountSignal, dbus::Error> read_mount_struct(
    dbus::Reader& reader, const std::string& normalized_root) {
    std::string_view dbus_id;
    std::string_view obj_path;
    std::string_view display_name;
    std::string_view stable_name;
    std::string_view x_content_types;
    std::string_view icon;
    std::string_view symbolic_icon;
    std::string_view encoding;
    bool user_visible = false;
    std::span<const std::byte> raw_fuse;
    std::span<const std::byte> raw_prefix;

    static_cast<void>(reader.enter_struct());
    take_if(reader.string(), dbus_id);
    take_if(reader.object_path(), obj_path);
    take_if(reader.string(), display_name);
    take_if(reader.string(), stable_name);
    take_if(reader.string(), x_content_types);
    take_if(reader.string(), icon);
    take_if(reader.string(), symbolic_icon);
    take_if(reader.string(), encoding);
    take_if(reader.boolean(), user_visible);
    take_if(reader.bytes(), raw_fuse);

    static_cast<void>(reader.enter_struct());
    take_if(reader.bytes(), raw_prefix);
    static_cast<void>(reader.enter_array());

    bool valid = user_visible;
    GvfsMountSpec spec;
    const std::string prefix_text = bytes_text(raw_prefix);
    if (prefix_text.size() > kMaxGvfsTextBytes || has_control_bytes(prefix_text)) {
        valid = false;
    } else {
        spec.mount_prefix =
            prefix_text.empty() ? std::string{"/"} : canonicalize_path_text(prefix_text);
    }

    std::size_t item_count = 0;
    while (!reader.at_end()) {
        std::string_view key;
        std::string_view var_sig;
        static_cast<void>(reader.enter_dict_entry());
        take_if(reader.string(), key);
        take_if(reader.enter_variant(), var_sig);
        ++item_count;
        if (var_sig == "ay") {
            std::span<const std::byte> raw_val;
            take_if(reader.bytes(), raw_val);
            if (valid) {
                const std::string val_text = bytes_text(raw_val);
                if (item_count > kMaxGvfsSpecItems || key.empty() ||
                    key.size() > kMaxGvfsKeyBytes || has_control_bytes(key) ||
                    val_text.size() > kMaxGvfsTextBytes || has_control_bytes(val_text)) {
                    valid = false;
                } else {
                    spec.set(std::string{key}, val_text);
                }
            }
        } else {
            static_cast<void>(reader.skip());
            valid = false;
        }
        static_cast<void>(reader.leave());
        static_cast<void>(reader.leave());
    }
    static_cast<void>(reader.leave());
    static_cast<void>(reader.leave());

    std::span<const std::byte> raw_default_loc;
    take_if(reader.bytes(), raw_default_loc);
    if (const auto left = reader.leave(); !left) {
        return std::unexpected(left.error());
    }

    if (!valid || dbus_id.empty() || dbus_id.size() > kMaxGvfsKeyBytes ||
        !dbus::is_bus_name(dbus_id) || obj_path.empty() || obj_path.size() > kMaxGvfsTextBytes ||
        !dbus::is_object_path(obj_path) || display_name.size() > kMaxGvfsTextBytes ||
        stable_name.size() > kMaxGvfsTextBytes || x_content_types.size() > kMaxGvfsTextBytes ||
        icon.size() > kMaxGvfsTextBytes || symbolic_icon.size() > kMaxGvfsTextBytes ||
        encoding.size() > kMaxGvfsKeyBytes || has_control_bytes(display_name) ||
        has_control_bytes(stable_name) || spec.type().empty()) {
        return ParsedGvfsMountSignal{.accepted = false, .mount = {}};
    }

    const std::string fuse_text = bytes_text(raw_fuse);
    std::filesystem::path fuse_path;
    if (!fuse_text.empty() && (normalized_root.empty() ||
                               !validate_gvfs_fuse_path(fuse_text, normalized_root, fuse_path))) {
        return ParsedGvfsMountSignal{.accepted = false, .mount = {}};
    }

    const std::string default_loc = bytes_text(raw_default_loc);
    if (default_loc.size() > kMaxGvfsTextBytes || has_control_bytes(default_loc)) {
        return ParsedGvfsMountSignal{.accepted = false, .mount = {}};
    }

    ParsedGvfsMountSignal result;
    result.accepted = true;
    result.mount.dbus_id.assign(dbus_id);
    result.mount.object_path.assign(obj_path);
    result.mount.display_name.assign(display_name);
    result.mount.stable_name.assign(stable_name);
    result.mount.icon.assign(icon);
    result.mount.symbolic_icon.assign(symbolic_icon);
    result.mount.fuse_mountpoint = std::move(fuse_path);
    result.mount.spec = std::move(spec);
    result.mount.default_location = default_loc;
    return result;
}

std::expected<void, dbus::Error> read_sanitized_strings(dbus::Reader& reader, std::size_t max_items,
                                                        std::vector<std::string>& out) {
    if (const auto entered = reader.enter_array(); !entered) {
        return std::unexpected(entered.error());
    }
    while (!reader.at_end()) {
        if (out.size() >= max_items) {
            return std::unexpected(dbus::Error{"too many string items"});
        }
        const auto item = reader.string();
        if (!item) {
            return std::unexpected(item.error());
        }
        if (item->size() > kMaxGvfsTextBytes) {
            return std::unexpected(dbus::Error{"string item exceeds limit"});
        }
        out.push_back(sanitize_remote_text(*item));
    }
    return reader.leave();
}

bool is_valid_mount_spec(const GvfsMountSpec& spec) noexcept {
    if (spec.type().empty() || spec.items.size() > kMaxGvfsSpecItems ||
        spec.mount_prefix.size() > kMaxGvfsTextBytes || has_control_bytes(spec.mount_prefix)) {
        return false;
    }
    return std::ranges::all_of(spec.items, [](const auto& pair) {
        return !pair.first.empty() && pair.first.size() <= kMaxGvfsKeyBytes &&
               !has_control_bytes(pair.first) && pair.second.size() <= kMaxGvfsTextBytes &&
               !has_control_bytes(pair.second);
    });
}

bool is_gvfs_well_known_name(std::string_view name) noexcept {
    return name == kGvfsDaemon || name.starts_with(kMountpointPrefix);
}

std::expected<void, dbus::Error> send_password_reply(dbus::MethodReply& reply, bool handled,
                                                     const GvfsPasswordReply& answer) {
    const bool aborted = answer.aborted;
    const bool anonymous = !aborted && answer.anonymous;
    const std::string_view password =
        (!aborted && !anonymous && answer.password != nullptr) ? answer.password->view() : "";
    const std::string_view username =
        (!aborted && !anonymous) ? std::string_view{answer.username} : "";
    const std::string_view domain = (!aborted && !anonymous) ? std::string_view{answer.domain} : "";
    const auto save = static_cast<std::uint32_t>((aborted || !handled) ? GvfsPasswordSave::never
                                                                       : answer.password_save);
    dbus::Writer body;
    static_cast<void>(body.boolean(handled));
    static_cast<void>(body.boolean(aborted));
    static_cast<void>(body.string(password));
    static_cast<void>(body.string(username));
    static_cast<void>(body.string(domain));
    static_cast<void>(body.boolean(anonymous));
    if (const auto ok = body.uint32(save); !ok) {
        return std::unexpected(ok.error());
    }
    return reply.reply(body);
}

std::expected<void, dbus::Error> send_choice_reply(dbus::MethodReply& reply, bool handled,
                                                   const GvfsChoiceReply& answer) {
    dbus::Writer body;
    static_cast<void>(body.boolean(handled));
    static_cast<void>(body.boolean(answer.aborted));
    if (const auto ok = body.uint32(answer.aborted ? 0U : answer.choice); !ok) {
        return std::unexpected(ok.error());
    }
    return reply.reply(body);
}

}  // namespace

std::string_view GvfsMountSpec::get(std::string_view key) const noexcept {
    const auto it =
        std::ranges::lower_bound(items, key, {}, &std::pair<std::string, std::string>::first);
    return (it != items.end() && it->first == key) ? std::string_view{it->second} : "";
}

void GvfsMountSpec::set(std::string key, std::string value) {
    const auto it =
        std::ranges::lower_bound(items, key, {}, &std::pair<std::string, std::string>::first);
    if (it != items.end() && it->first == key) {
        it->second = std::move(value);
        return;
    }
    items.emplace(it, std::move(key), std::move(value));
}

std::expected<ParsedGvfsUri, GvfsError> parse_gvfs_uri(std::string_view uri) {
    auto fail = []() -> std::unexpected<GvfsError> {
        return std::unexpected(
            GvfsError{GvfsErrorKind::invalid_uri, core::tr("Invalid network address")});
    };

    if (uri.empty() || uri.size() > kMaxGvfsUriBytes || has_control_bytes(uri)) {
        return fail();
    }
    const std::size_t sep = uri.find("://");
    if (sep == std::string_view::npos || sep == 0) {
        return fail();
    }
    const std::string_view raw_scheme = uri.substr(0, sep);
    if (!is_ascii_alpha(raw_scheme.front()) || !std::ranges::all_of(raw_scheme, [](char ch) {
            return is_ascii_alnum(ch) || ch == '+' || ch == '-' || ch == '.';
        })) {
        return fail();
    }
    const std::string scheme = ascii_tolower(raw_scheme);
    const bool is_smb = scheme == "smb";
    const bool is_sftp = scheme == "sftp" || scheme == "ssh";
    const bool is_ftp = scheme == "ftp" || scheme == "ftps" || scheme == "ftpis";
    const bool is_dav = scheme == "dav" || scheme == "davs";
    const bool is_phone = scheme == "mtp" || scheme == "gphoto2";
    if (!is_smb && !is_sftp && !is_ftp && !is_dav && !is_phone) {
        return fail();
    }

    std::string_view rest = uri.substr(sep + 3);
    if (const std::size_t q_or_hash = rest.find_first_of("?#");
        q_or_hash != std::string_view::npos) {
        rest = rest.substr(0, q_or_hash);
    }
    const std::size_t path_start = rest.find('/');
    const std::string_view authority =
        path_start == std::string_view::npos ? rest : rest.substr(0, path_start);
    const std::string_view raw_path =
        path_start == std::string_view::npos ? std::string_view{} : rest.substr(path_start);
    if (authority.empty()) {
        return fail();
    }

    if (is_phone) {
        // gvfs mtp and gphoto2 compare host verbatim against ID_SERIAL (HostnameIsInetAddress is
        // unset), so preserve case and allow escaped colons, spaces or slashes in the authority.
        std::string decoded_host;
        if (!percent_decode(authority, /*reject_slash=*/false, decoded_host) ||
            decoded_host.empty()) {
            return fail();
        }
        std::vector<std::string> segments;
        for (std::size_t pos = 0; pos < raw_path.size();) {
            const std::size_t slash = raw_path.find('/', pos);
            const std::size_t end = slash == std::string_view::npos ? raw_path.size() : slash;
            const std::string_view raw_seg = raw_path.substr(pos, end - pos);
            if (!raw_seg.empty()) {
                std::string decoded_seg;
                if (!percent_decode(raw_seg, /*reject_slash=*/true, decoded_seg)) {
                    return fail();
                }
                segments.push_back(std::move(decoded_seg));
            }
            if (slash == std::string_view::npos) {
                break;
            }
            pos = slash + 1;
        }
        ParsedGvfsUri out;
        out.scheme = scheme;
        out.spec.mount_prefix = "/";
        out.spec.set("type", scheme);
        out.spec.set("host", std::move(decoded_host));
        out.path = canonicalize_segments(segments);
        return out;
    }

    bool had_password = false;
    std::string decoded_user;
    std::string_view hostport = authority;
    if (const std::size_t at = authority.rfind('@'); at != std::string_view::npos) {
        const std::string_view raw_userinfo = authority.substr(0, at);
        hostport = authority.substr(at + 1);
        std::string_view raw_user = raw_userinfo;
        if (const std::size_t colon = raw_userinfo.find(':'); colon != std::string_view::npos) {
            had_password = (colon + 1 < raw_userinfo.size());
            raw_user = raw_userinfo.substr(0, colon);
        }
        if (!percent_decode(raw_user, /*reject_slash=*/false, decoded_user)) {
            return fail();
        }
    }
    if (hostport.empty()) {
        return fail();
    }

    bool is_ipv6 = false;
    std::string decoded_host;
    bool has_port = false;
    std::uint16_t port = 0;

    if (hostport.front() == '[') {
        const std::size_t close = hostport.find(']');
        if (close == std::string_view::npos) {
            return fail();
        }
        const std::string_view inside = hostport.substr(1, close - 1);
        const std::string_view trailing = hostport.substr(close + 1);
        if (!is_valid_ipv6_literal(inside)) {
            return fail();
        }
        if (!trailing.empty()) {
            if (trailing.front() != ':' || !parse_port(trailing.substr(1), port)) {
                return fail();
            }
            has_port = true;
        }
        is_ipv6 = true;
        decoded_host = ascii_tolower(inside);
    } else {
        std::string_view raw_host = hostport;
        if (const std::size_t colon = hostport.find(':'); colon != std::string_view::npos) {
            raw_host = hostport.substr(0, colon);
            if (!parse_port(hostport.substr(colon + 1), port)) {
                return fail();
            }
            has_port = true;
        }
        if (!percent_decode(raw_host, /*reject_slash=*/true, decoded_host) ||
            decoded_host.empty()) {
            return fail();
        }
        if (decoded_host.find_first_of("/[]: \t") != std::string::npos) {
            return fail();
        }
    }

    // Decode each path segment separately, rejecting %00, %2F, and invalid escapes.
    std::vector<std::string> segments;
    for (std::size_t pos = 0; pos < raw_path.size();) {
        const std::size_t slash = raw_path.find('/', pos);
        const std::size_t end = slash == std::string_view::npos ? raw_path.size() : slash;
        const std::string_view raw_seg = raw_path.substr(pos, end - pos);
        if (!raw_seg.empty()) {
            std::string decoded_seg;
            if (!percent_decode(raw_seg, /*reject_slash=*/true, decoded_seg)) {
                return fail();
            }
            segments.push_back(std::move(decoded_seg));
        }
        if (slash == std::string_view::npos) {
            break;
        }
        pos = slash + 1;
    }

    ParsedGvfsUri out;
    out.scheme = scheme;
    out.had_password = had_password;

    if (is_smb) {
        if (segments.empty()) {
            return std::unexpected(
                GvfsError{GvfsErrorKind::invalid_uri,
                          core::tr("SMB address needs a share name, e.g. smb://server/share")});
        }
        // smb keeps IPv6 brackets and folds UTF-8 names (gvfs client/smburi.c).
        const std::string server =
            is_ipv6 ? ("[" + decoded_host + "]") : normalize_smb_name(decoded_host);
        const std::string& share = segments.front();
        if (share == "." || share == "..") {
            return fail();
        }
        out.spec.set("type", "smb-share");
        out.spec.set("server", server);
        out.spec.set("share", normalize_smb_name(share));
        out.path = canonicalize_segments(
            std::span<const std::string>{segments.data() + 1, segments.size() - 1});
        if (has_port && port != 445U) {
            out.spec.set("port", std::to_string(port));
        }
        if (!decoded_user.empty()) {
            if (const std::size_t semi = decoded_user.find(';'); semi != std::string::npos) {
                if (semi > 0) {
                    out.spec.set("domain", decoded_user.substr(0, semi));
                }
                if (semi + 1 < decoded_user.size()) {
                    out.spec.set("user", decoded_user.substr(semi + 1));
                }
            } else {
                out.spec.set("user", decoded_user);
            }
        }
        return out;
    }

    const std::string host_lower = is_ipv6 ? decoded_host : ascii_tolower(decoded_host);
    if (!decoded_user.empty()) {
        out.spec.set("user", decoded_user);
    }
    if (is_dav) {
        // dav/davs keep IPv6 brackets and carry the path in mount_prefix (daemon/gvfsbackenddav.c).
        const bool ssl = scheme == "davs";
        out.spec.set("type", "dav");
        out.spec.set("ssl", ssl ? "true" : "false");
        out.spec.set("host", is_ipv6 ? ("[" + host_lower + "]") : host_lower);
        if (has_port && port != (ssl ? 443U : 80U)) {
            out.spec.set("port", std::to_string(port));
        }
        out.spec.mount_prefix = canonicalize_segments(segments);
        out.path = "/";
        return out;
    }

    // sftp/ssh and ftp/ftps/ftpis have HostnameIsInetAddress=true, stripping IPv6 brackets.
    const std::uint16_t default_port = is_sftp ? 22U : (scheme == "ftpis" ? 990U : 21U);
    out.spec.set("type", is_sftp ? std::string{"sftp"} : scheme);
    out.spec.set("host", host_lower);
    if (has_port && port != default_port) {
        out.spec.set("port", std::to_string(port));
    }
    out.path = canonicalize_segments(segments);
    return out;
}

std::expected<void, dbus::Error> write_gvfs_mount_spec(dbus::Writer& writer,
                                                       const GvfsMountSpec& spec) {
    const std::string_view prefix =
        spec.mount_prefix.empty() ? std::string_view{"/"} : spec.mount_prefix;
    static_cast<void>(writer.open_struct());
    static_cast<void>(write_nul_bytes(writer, prefix));
    static_cast<void>(writer.open_array("{sv}"));
    for (const auto& [key, value] : spec.items) {
        static_cast<void>(writer.open_dict_entry());
        static_cast<void>(writer.string(key));
        static_cast<void>(writer.open_variant("ay"));
        static_cast<void>(write_nul_bytes(writer, value));
        static_cast<void>(writer.close());
        static_cast<void>(writer.close());
    }
    static_cast<void>(writer.close());
    return writer.close();
}

bool validate_gvfs_fuse_path(std::string_view raw, const std::filesystem::path& gvfs_root,
                             std::filesystem::path& out) {
    const std::string root = normalize_root_string(gvfs_root);
    if (root.empty() || raw.empty() || raw.size() > kMaxGvfsTextBytes || has_control_bytes(raw) ||
        raw.size() <= root.size() + 1 || !raw.starts_with(root) || raw[root.size()] != '/') {
        return false;
    }
    const std::string_view child = raw.substr(root.size() + 1);
    if (child.empty() || child == "." || child == ".." ||
        child.find('/') != std::string_view::npos) {
        return false;
    }
    out = std::filesystem::path{raw};
    return true;
}

bool is_busy_error(const dbus::CallError& error) noexcept {
    return error.kind == dbus::CallErrorKind::remote &&
           (has_gio_code(error.name, "26") || error.name.ends_with(".Busy") ||
            error.name.ends_with(".DeviceBusy"));
}

std::expected<std::vector<GvfsMount>, dbus::Error> parse_gvfs_mounts(
    const dbus::MessageView& message, const std::filesystem::path& gvfs_root,
    const dbus::Limits& limits) {
    if (message.header.signature != "a(sossssssbay(aya{sv})ay)") {
        return std::unexpected(dbus::Error{"unexpected ListMounts2 signature"});
    }
    const std::string normalized_root = normalize_root_string(gvfs_root);
    dbus::Reader reader = message.reader(limits);
    if (const auto entered = reader.enter_array(); !entered) {
        return std::unexpected(entered.error());
    }
    std::vector<GvfsMount> mounts;
    std::size_t seen = 0;
    while (!reader.at_end()) {
        if (seen >= kMaxGvfsMounts) {
            return std::unexpected(dbus::Error{"too many gvfs mounts"});
        }
        ++seen;
        auto entry = read_mount_struct(reader, normalized_root);
        if (!entry) {
            return std::unexpected(entry.error());
        }
        if (entry->accepted) {
            mounts.push_back(std::move(entry->mount));
        }
    }
    static_cast<void>(reader.leave());
    if (const auto finished = reader.finish(); !finished) {
        return std::unexpected(finished.error());
    }
    return mounts;
}

std::expected<ParsedGvfsMountSignal, dbus::Error> parse_gvfs_mount_signal(
    const dbus::MessageView& message, const std::filesystem::path& gvfs_root,
    const dbus::Limits& limits) {
    if (message.header.signature != "(sossssssbay(aya{sv})ay)") {
        return std::unexpected(dbus::Error{"unexpected MountTracker signal signature"});
    }
    dbus::Reader reader = message.reader(limits);
    auto entry = read_mount_struct(reader, normalize_root_string(gvfs_root));
    if (!entry) {
        return std::unexpected(entry.error());
    }
    if (const auto finished = reader.finish(); !finished) {
        return std::unexpected(finished.error());
    }
    return entry;
}

std::expected<GvfsPasswordPrompt, dbus::Error> parse_gvfs_ask_password(
    const dbus::MessageView& message, const dbus::Limits& limits) {
    if (message.header.signature != "sssu") {
        return std::unexpected(dbus::Error{"unexpected AskPassword signature"});
    }
    dbus::Reader reader = message.reader(limits);
    std::string_view msg;
    std::string_view user;
    std::string_view domain;
    std::uint32_t flags = 0;
    take_if(reader.string(), msg);
    take_if(reader.string(), user);
    take_if(reader.string(), domain);
    take_if(reader.uint32(), flags);
    if (const auto finished = reader.finish(); !finished) {
        return std::unexpected(finished.error());
    }
    if (msg.size() > kMaxGvfsTextBytes || user.size() > kMaxGvfsTextBytes ||
        domain.size() > kMaxGvfsTextBytes) {
        return std::unexpected(dbus::Error{"AskPassword field exceeds limit"});
    }
    return GvfsPasswordPrompt{
        .message = sanitize_remote_text(msg),
        .default_user = sanitize_remote_text(user),
        .default_domain = sanitize_remote_text(domain),
        .flags = static_cast<GvfsPasswordFlags>(flags),
    };
}

std::expected<GvfsQuestionPrompt, dbus::Error> parse_gvfs_ask_question(
    const dbus::MessageView& message, const dbus::Limits& limits) {
    if (message.header.signature != "sas") {
        return std::unexpected(dbus::Error{"unexpected AskQuestion signature"});
    }
    dbus::Reader reader = message.reader(limits);
    const auto msg = reader.string();
    if (!msg) {
        return std::unexpected(msg.error());
    }
    if (msg->size() > kMaxGvfsTextBytes) {
        return std::unexpected(dbus::Error{"AskQuestion message exceeds limit"});
    }
    std::vector<std::string> choices;
    if (const auto ok = read_sanitized_strings(reader, kMaxGvfsChoices, choices); !ok) {
        return std::unexpected(ok.error());
    }
    if (const auto finished = reader.finish(); !finished) {
        return std::unexpected(finished.error());
    }
    return GvfsQuestionPrompt{.message = sanitize_remote_text(*msg), .choices = std::move(choices)};
}

std::expected<GvfsProcessesPrompt, dbus::Error> parse_gvfs_show_processes(
    const dbus::MessageView& message, const dbus::Limits& limits) {
    if (message.header.signature != "sasai") {
        return std::unexpected(dbus::Error{"unexpected ShowProcesses signature"});
    }
    dbus::Reader reader = message.reader(limits);
    const auto msg = reader.string();
    if (!msg) {
        return std::unexpected(msg.error());
    }
    if (msg->size() > kMaxGvfsTextBytes) {
        return std::unexpected(dbus::Error{"ShowProcesses message exceeds limit"});
    }
    std::vector<std::string> choices;
    if (const auto ok = read_sanitized_strings(reader, kMaxGvfsChoices, choices); !ok) {
        return std::unexpected(ok.error());
    }
    if (const auto entered = reader.enter_array(); !entered) {
        return std::unexpected(entered.error());
    }
    std::vector<std::int32_t> pids;
    while (!reader.at_end()) {
        if (pids.size() >= kMaxGvfsProcesses) {
            return std::unexpected(dbus::Error{"too many ShowProcesses pids"});
        }
        const auto pid = reader.int32();
        if (!pid) {
            return std::unexpected(pid.error());
        }
        pids.push_back(*pid);
    }
    static_cast<void>(reader.leave());
    if (const auto finished = reader.finish(); !finished) {
        return std::unexpected(finished.error());
    }
    return GvfsProcessesPrompt{
        .message = sanitize_remote_text(*msg),
        .choices = std::move(choices),
        .pids = std::move(pids),
    };
}

std::filesystem::path default_gvfs_root() {
    const char* const runtime_dir = std::getenv("XDG_RUNTIME_DIR");
    if (runtime_dir == nullptr || runtime_dir[0] != '/') {
        return {};
    }
    const std::string normalized =
        normalize_root_string(std::filesystem::path{runtime_dir} / "gvfs");
    return normalized.empty() ? std::filesystem::path{} : std::filesystem::path{normalized};
}

struct Gvfs::Impl {
    enum class PromptKind : std::uint8_t {
        none,
        password,
        question,
        processes,
        aborted_signal,
    };

    struct MountKey {
        std::string dbus_id;
        std::string object_path;

        bool operator==(const MountKey&) const = default;
    };

    struct PendingMount {
        MountId id{0};
        GvfsMountSpec spec;
        std::string path;
        std::string op_path;
        MountCallbacks callbacks;
        MountDone done;
        core::EventLoop::SourceId timer{0};
        core::EventLoop::SourceId fuse_timer{0};
        std::uint8_t fuse_retries{0};
        bool waiting_for_bus{false};
        bool baseline_known{false};
        std::vector<MountKey> baseline_mounts;
        bool mount_location_done{false};
        bool mount_location_created{false};
        bool list_refresh_in_flight{false};
        bool prompted{false};
        bool allow_cancel_retry{false};
        bool retried_after_cancel{false};
        bool cancelled{false};
        bool finished{false};
        PromptKind open_prompt{PromptKind::none};
        dbus::MethodReply open_reply;
        std::uint64_t prompt_gen{0};
    };

    struct CancelledMount {
        MountId id{0};
        GvfsMountSpec spec;
        bool baseline_known{false};
        std::vector<MountKey> baseline_mounts;
        bool prompted{false};
    };

    struct RecentCancel {
        GvfsMountSpec spec;
        std::chrono::steady_clock::time_point at;
    };

    struct PendingPush {
        PushId id{0};
        std::filesystem::path mount_point;
        std::string remote_path;
        std::filesystem::path part_path;
        dbus::UniqueFd source_fd;
        std::uint64_t size{0};

        std::string dbus_id;
        std::string object_path;
        std::string progress_path;
        dbus::Connection::CallId call_serial{0};

        PushProgress on_progress;
        PushDone on_done;
        core::EventLoop::SourceId timer{0};

        bool waiting_for_bus{false};
        bool sent{false};
        bool abandoned{false};
        bool cleaning{false};
        bool saw_progress{false};
        bool all_sent{false};
        std::uint64_t max_reported{0};
        std::uint64_t last_raw_current{0};
        std::uint8_t restarts{0};
    };

    struct IncomingPrompt {
        MountId mount_id{0};
        PromptKind kind{PromptKind::none};
        std::string sender;
        GvfsPasswordPrompt password_prompt;
        GvfsQuestionPrompt question_prompt;
        GvfsProcessesPrompt processes_prompt;
        dbus::MethodReply reply;
        std::uint64_t epoch{0};
        bool counted{false};
        bool decided{false};
        std::size_t remaining{0};
    };

    std::shared_ptr<bool> alive{std::make_shared<bool>(true)};
    core::EventLoop& loop;
    std::function<void()> changed;
    dbus::Address bus_address;
    std::filesystem::path gvfs_root;
    Timeouts timeouts;
    ReconnectBackoff backoff;

    std::unique_ptr<dbus::Connection> connection;
    std::unique_ptr<dbus::ObjectServer> server;
    std::unique_ptr<DbusLoop> bus;
    bool unavailable_logged{false};
    bool ever_connected{false};
    bool initial_mounts_known{false};
    bool initial_query_pending{false};

    std::string daemon_owner;
    std::vector<GvfsMount> mounts;
    std::vector<std::string> verified_senders;
    std::size_t pending_verifications{0};
    std::uint64_t verification_epoch{0};

    MountId next_mount_id{1};
    std::map<MountId, std::unique_ptr<PendingMount>> pending_mounts;
    std::vector<CancelledMount> cancelled_mounts;
    std::vector<RecentCancel> recent_cancelled;

    PushId next_push_id{1};
    std::map<PushId, std::unique_ptr<PendingPush>> pending_pushes;
    CleanupRunner cleanup_runner;
    std::function<void()> cleanups_changed;

    Impl(core::EventLoop& event_loop, std::function<void()> on_change, std::filesystem::path root,
         std::chrono::milliseconds reconnect_initial, std::chrono::milliseconds reconnect_max,
         Timeouts limits)
        : loop{event_loop},
          changed{std::move(on_change)},
          gvfs_root{std::move(root)},
          timeouts{limits},
          backoff{"gvfs", reconnect_initial, reconnect_max} {}

    ~Impl() {
        *alive = false;
        backoff.cancel(loop);
        for (const auto& [id, op] : pending_mounts) {
            loop.remove(op->timer);
            loop.remove(op->fuse_timer);
        }
        for (const auto& [id, op] : pending_pushes) {
            loop.remove(op->timer);
        }
        // Destroy ObjectServer before MethodReply handles so unanswered prompts never write to a
        // closing connection.
        server.reset();
        pending_mounts.clear();
        cancelled_mounts.clear();
        recent_cancelled.clear();
        auto pushes = std::move(pending_pushes);
        pending_pushes.clear();
        bus.reset();
        connection.reset();
        const GvfsError lost{GvfsErrorKind::no_gvfs, core::tr("Lost connection to the server")};
        for (auto& [id, op] : pushes) {
            if (!op->abandoned && op->on_done) {
                const PushDone done = std::move(op->on_done);
                done(lost, false);
            }
        }
    }

    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;
    Impl(Impl&&) = delete;
    Impl& operator=(Impl&&) = delete;

    [[nodiscard]] bool available() const noexcept {
        return connection != nullptr && !connection->lost() && bus != nullptr && !bus->lost();
    }

    void sync() const {
        if (bus) {
            bus->sync();
        }
    }

    void log_unavailable(std::string_view reason) {
        if (!unavailable_logged) {
            unavailable_logged = true;
            log::info("gvfs: no session bus ({}): network mounts are unavailable", reason);
        }
    }

    void notify_changed() {
        if (changed) {
            const std::function<void()> on_change = changed;
            on_change();
        }
    }

    void clear_mounts() {
        if (!mounts.empty()) {
            mounts.clear();
            notify_changed();
        }
    }

    [[nodiscard]] const GvfsMount* find_matching_mount(const GvfsMountSpec& spec) const noexcept {
        const auto exact = std::ranges::find_if(
            mounts, [&](const GvfsMount& m) { return mount_matches_spec(m, spec); });
        if (exact != mounts.end()) {
            return &*exact;
        }
        const auto relaxed = std::ranges::find_if(
            mounts, [&](const GvfsMount& m) { return mount_matches_spec_relaxed(m, spec); });
        return relaxed == mounts.end() ? nullptr : &*relaxed;
    }

    [[nodiscard]] std::vector<MountKey> snapshot_mount_keys() const {
        std::vector<MountKey> keys;
        keys.reserve(mounts.size());
        for (const GvfsMount& m : mounts) {
            keys.push_back(MountKey{.dbus_id = m.dbus_id, .object_path = m.object_path});
        }
        return keys;
    }

    [[nodiscard]] static bool is_in_baseline(const GvfsMount& mount,
                                             const std::vector<MountKey>& baseline) noexcept {
        return std::ranges::any_of(baseline, [&](const MountKey& key) {
            return key.dbus_id == mount.dbus_id && key.object_path == mount.object_path;
        });
    }

    [[nodiscard]] const GvfsMount* find_cleanup_mount(
        const GvfsMountSpec& spec, bool baseline_known,
        const std::vector<MountKey>& baseline) const noexcept {
        if (!baseline_known) {
            return nullptr;
        }
        const GvfsMount* exact = nullptr;
        for (const GvfsMount& m : mounts) {
            if (!is_in_baseline(m, baseline) && mount_matches_spec(m, spec)) {
                if (exact != nullptr) {
                    return nullptr;
                }
                exact = &m;
            }
        }
        if (exact != nullptr) {
            return exact;
        }
        const GvfsMount* relaxed = nullptr;
        for (const GvfsMount& m : mounts) {
            if (!is_in_baseline(m, baseline) && mount_matches_spec_relaxed(m, spec)) {
                if (relaxed != nullptr) {
                    return nullptr;
                }
                relaxed = &m;
            }
        }
        return relaxed;
    }

    [[nodiscard]] bool has_active_mount_for(const GvfsMount& mount) const noexcept {
        return std::ranges::any_of(pending_mounts, [&](const auto& pair) {
            const PendingMount& op = *pair.second;
            return !op.cancelled && !op.finished &&
                   (mount_matches_spec(mount, op.spec) ||
                    mount_matches_spec_relaxed(mount, op.spec));
        });
    }

    void remove_op_object(PendingMount& op) {
        if (server && !op.op_path.empty()) {
            server->remove_object(op.op_path);
            op.op_path.clear();
        }
    }

    void stop_mount_timer(PendingMount& op) {
        if (op.timer != 0) {
            loop.remove(op.timer);
            op.timer = 0;
        }
    }

    void stop_fuse_timer(PendingMount& op) {
        if (op.fuse_timer != 0) {
            loop.remove(op.fuse_timer);
            op.fuse_timer = 0;
        }
    }

    void start_mount_timer(PendingMount& op) {
        stop_mount_timer(op);
        const MountId id = op.id;
        op.timer =
            loop.add_timer(timeouts.mount, std::chrono::milliseconds{0}, [this, guard = alive, id] {
                if (*guard) {
                    abort_mount(
                        id, GvfsError{GvfsErrorKind::timeout, core::tr("Server did not respond")});
                }
            });
    }

    static void reply_aborted(PromptKind kind, dbus::MethodReply& reply, bool handled) {
        if (kind == PromptKind::password) {
            [[maybe_unused]] const auto sent =
                send_password_reply(reply, handled, GvfsPasswordReply{.aborted = true});
        } else if (kind == PromptKind::question || kind == PromptKind::processes) {
            [[maybe_unused]] const auto sent =
                send_choice_reply(reply, handled, GvfsChoiceReply{.aborted = true, .choice = 0});
        } else {
            [[maybe_unused]] const auto sent = reply.reply();
        }
    }

    void abort_open_prompt(PendingMount& op) {
        if (op.open_prompt == PromptKind::none) {
            return;
        }
        const PromptKind kind = op.open_prompt;
        dbus::MethodReply reply = std::move(op.open_reply);
        op.open_prompt = PromptKind::none;
        ++op.prompt_gen;
        reply_aborted(kind, reply, true);
        sync();
    }

    void fail_all_pending_mounts(const GvfsError& error) {
        if (pending_mounts.empty()) {
            return;
        }
        const std::shared_ptr<bool> guard = alive;
        auto ops = std::move(pending_mounts);
        pending_mounts.clear();
        verified_senders.clear();
        for (auto& [id, op] : ops) {
            stop_mount_timer(*op);
            stop_fuse_timer(*op);
            abort_open_prompt(*op);
            remove_op_object(*op);
            op->finished = true;
        }
        for (auto& [id, op] : ops) {
            if (op->done) {
                const MountDone done = std::move(op->done);
                done({}, error);
                if (!*guard) {
                    return;
                }
            }
        }
    }

    void finish_mount(MountId id, const GvfsMountResult& result, const GvfsError& error) {
        const auto it = pending_mounts.find(id);
        if (it == pending_mounts.end()) {
            return;
        }
        std::unique_ptr<PendingMount> op = std::move(it->second);
        pending_mounts.erase(it);
        stop_mount_timer(*op);
        stop_fuse_timer(*op);
        abort_open_prompt(*op);
        remove_op_object(*op);
        op->finished = true;
        if (pending_mounts.empty()) {
            verified_senders.clear();
        }
        if (op->done) {
            const MountDone done = std::move(op->done);
            done(result, error);
        }
    }

    void abort_mount(MountId id, const GvfsError& error) {
        const auto it = pending_mounts.find(id);
        if (it == pending_mounts.end()) {
            return;
        }
        PendingMount& op = *it->second;
        if (op.cancelled || op.finished) {
            return;
        }
        const bool cleanup_now = op.mount_location_done && op.mount_location_created &&
                                 !op.list_refresh_in_flight && op.prompted && op.baseline_known;
        const GvfsMountSpec cleanup_spec = cleanup_now ? op.spec : GvfsMountSpec{};
        const std::vector<MountKey> cleanup_baseline =
            cleanup_now ? op.baseline_mounts : std::vector<MountKey>{};
        if (!op.waiting_for_bus && !op.mount_location_done) {
            cancelled_mounts.push_back(CancelledMount{.id = op.id,
                                                      .spec = op.spec,
                                                      .baseline_known = op.baseline_known,
                                                      .baseline_mounts = op.baseline_mounts,
                                                      .prompted = op.prompted});
        }
        const std::shared_ptr<bool> guard = alive;
        op.cancelled = true;
        finish_mount(id, {}, error);
        if (*guard && cleanup_now) {
            if (const GvfsMount* const stale =
                    find_cleanup_mount(cleanup_spec, true, cleanup_baseline);
                stale != nullptr && !has_active_mount_for(*stale)) {
                send_unmount_raw(stale->dbus_id, stale->object_path, {});
            }
        }
    }

    void prune_recent_cancelled(std::chrono::steady_clock::time_point now) {
        std::erase_if(recent_cancelled, [&](const RecentCancel& entry) {
            return now - entry.at > kRecentCancelWindow;
        });
    }

    void record_recent_cancel(const GvfsMountSpec& spec) {
        const auto now = std::chrono::steady_clock::now();
        prune_recent_cancelled(now);
        std::erase_if(recent_cancelled,
                      [&](const RecentCancel& entry) { return entry.spec == spec; });
        if (recent_cancelled.size() >= kMaxRecentCancelled) {
            recent_cancelled.erase(recent_cancelled.begin());
        }
        recent_cancelled.push_back(RecentCancel{.spec = spec, .at = now});
    }

    bool consume_recent_cancel_match(const GvfsMountSpec& spec) {
        const auto now = std::chrono::steady_clock::now();
        prune_recent_cancelled(now);
        const bool in_flight = std::ranges::any_of(
            cancelled_mounts, [&](const CancelledMount& m) { return m.spec == spec; });
        const std::size_t erased = std::erase_if(
            recent_cancelled, [&](const RecentCancel& entry) { return entry.spec == spec; });
        return in_flight || erased > 0;
    }

    void cancel_mount(MountId id) {
        if (const auto it = pending_mounts.find(id);
            it != pending_mounts.end() && !it->second->waiting_for_bus && !it->second->cancelled &&
            !it->second->finished) {
            record_recent_cancel(it->second->spec);
        }
        abort_mount(id, GvfsError{GvfsErrorKind::cancelled, core::tr("Cancelled")});
    }

    void on_connect_failed(std::string_view reason) {
        if (!ever_connected) {
            log_unavailable(reason);
            fail_all_pending_mounts(
                GvfsError{GvfsErrorKind::no_gvfs, core::tr("gvfs is not available")});
            fail_all_pending_pushes(
                GvfsError{GvfsErrorKind::not_supported, core::tr("Operation not supported")});
            return;
        }
        backoff.note_attempt_failed(reason);
        retry();
    }

    void on_bus_lost() {
        const std::shared_ptr<bool> guard = alive;
        const std::string reason = connection ? std::string{connection->last_error().reason}
                                              : std::string{"connection lost"};
        daemon_owner.clear();
        initial_mounts_known = false;
        initial_query_pending = false;
        verified_senders.clear();
        ++verification_epoch;
        pending_verifications = 0;
        cancelled_mounts.clear();
        recent_cancelled.clear();
        server.reset();
        fail_all_pending_mounts(
            GvfsError{GvfsErrorKind::no_gvfs, core::tr("gvfs is not available")});
        if (!*guard) {
            return;
        }
        fail_all_pending_pushes(
            GvfsError{GvfsErrorKind::no_gvfs, core::tr("Lost connection to the server")});
        if (!*guard) {
            return;
        }
        if (!ever_connected) {
            log_unavailable(reason);
            return;
        }
        backoff.note_lost(reason);
        clear_mounts();
        if (!*guard) {
            return;
        }
        retry();
    }

    void retry() {
        if (!ever_connected || bus_address.target.empty()) {
            return;
        }
        backoff.schedule(loop, alive, [this] {
            server.reset();
            bus.reset();
            connection.reset();
            connect();
        });
    }

    void on_name_owner_changed(const dbus::ReceivedMessage& message) {
        if (message.header().signature != "sss") {
            return;
        }
        dbus::Reader reader = message.reader();
        std::string_view name;
        std::string_view old_owner;
        std::string_view new_owner;
        take_if(reader.string(), name);
        take_if(reader.string(), old_owner);
        take_if(reader.string(), new_owner);
        if (!reader.finish() || name != kGvfsDaemon) {
            return;
        }
        const std::shared_ptr<bool> guard = alive;
        if (new_owner.empty()) {
            daemon_owner.clear();
            initial_mounts_known = true;
            initial_query_pending = false;
            verified_senders.clear();
            cancelled_mounts.clear();
            recent_cancelled.clear();
            clear_mounts();
            if (*guard) {
                fail_all_pending_mounts(
                    GvfsError{GvfsErrorKind::no_gvfs, core::tr("gvfs is not available")});
            }
            if (*guard) {
                fail_all_pending_pushes(
                    GvfsError{GvfsErrorKind::no_gvfs, core::tr("Lost connection to the server")});
            }
            return;
        }
        if (daemon_owner != new_owner) {
            daemon_owner.assign(new_owner);
            list_mounts([this, guard = alive](bool ok) {
                if (*guard && ok) {
                    initial_mounts_known = true;
                }
            });
        }
    }

    void on_mounted_signal(const dbus::ReceivedMessage& message) {
        if (!daemon_owner.empty() && message.header().sender != daemon_owner) {
            return;
        }
        const auto parsed = parse_gvfs_mount_signal(message.view, gvfs_root);
        if (!parsed) {
            log::debug("gvfs: ignoring malformed Mounted signal ({})", parsed.error().reason);
            return;
        }
        if (!parsed->accepted) {
            return;
        }
        const GvfsMount& fresh = parsed->mount;

        const auto existing = std::ranges::find_if(mounts, [&](const GvfsMount& m) {
            return m.dbus_id == fresh.dbus_id && m.object_path == fresh.object_path;
        });
        if (existing != mounts.end()) {
            if (*existing != fresh) {
                *existing = fresh;
                notify_changed();
            }
            return;
        }
        mounts.push_back(fresh);
        notify_changed();
    }

    void on_unmounted_signal(const dbus::ReceivedMessage& message) {
        if (!daemon_owner.empty() && message.header().sender != daemon_owner) {
            return;
        }
        const auto parsed = parse_gvfs_mount_signal(message.view, gvfs_root);
        if (!parsed) {
            log::debug("gvfs: ignoring malformed Unmounted signal ({})", parsed.error().reason);
            return;
        }
        if (!parsed->accepted) {
            return;
        }
        const GvfsMount& gone = parsed->mount;
        const std::shared_ptr<bool> guard = alive;
        const std::size_t removed = std::erase_if(mounts, [&](const GvfsMount& m) {
            return m.dbus_id == gone.dbus_id && m.object_path == gone.object_path;
        });
        fail_pushes_for_mount(gone.dbus_id, gone.object_path, gone.fuse_mountpoint);
        if (*guard && removed > 0) {
            notify_changed();
        }
    }

    std::expected<void, dbus::Error> add_matches() {
        auto subscribe = [&](dbus::MatchRule rule, auto fn) -> std::expected<void, dbus::Error> {
            const auto sub = connection->add_match(
                std::move(rule), [this, guard = alive, fn](const dbus::ReceivedMessage& msg) {
                    if (*guard) {
                        (this->*fn)(msg);
                    }
                });
            if (!sub) {
                return std::unexpected(sub.error());
            }
            return {};
        };

        dbus::MatchRule owner_rule;
        owner_rule.sender = std::string{kBusService};
        owner_rule.path = std::string{kBusPath};
        owner_rule.interface = std::string{kBusService};
        owner_rule.member = "NameOwnerChanged";
        owner_rule.arg0 = std::string{kGvfsDaemon};
        owner_rule.has_arg0 = true;
        if (const auto ok = subscribe(std::move(owner_rule), &Impl::on_name_owner_changed); !ok) {
            return ok;
        }

        dbus::MatchRule mounted_rule;
        mounted_rule.sender = std::string{kGvfsDaemon};
        mounted_rule.path = std::string{kMountTrackerPath};
        mounted_rule.interface = std::string{kMountTracker};
        mounted_rule.member = "Mounted";
        if (const auto ok = subscribe(std::move(mounted_rule), &Impl::on_mounted_signal); !ok) {
            return ok;
        }

        dbus::MatchRule unmounted_rule;
        unmounted_rule.sender = std::string{kGvfsDaemon};
        unmounted_rule.path = std::string{kMountTrackerPath};
        unmounted_rule.interface = std::string{kMountTracker};
        unmounted_rule.member = "Unmounted";
        return subscribe(std::move(unmounted_rule), &Impl::on_unmounted_signal);
    }

    void flush_waiting_mounts() {
        if (!available() || !connection->ready() || initial_query_pending) {
            return;
        }
        std::vector<MountId> ready_ids;
        for (const auto& [id, op] : pending_mounts) {
            if (op->waiting_for_bus && !op->cancelled && !op->finished) {
                ready_ids.push_back(id);
            }
        }
        const std::shared_ptr<bool> guard = alive;
        for (const MountId id : ready_ids) {
            if (!*guard) {
                return;
            }
            if (const auto it = pending_mounts.find(id);
                it != pending_mounts.end() && it->second->waiting_for_bus) {
                send_mount_location(*it->second);
            }
        }
        if (*guard) {
            flush_waiting_pushes();
        }
    }

    void on_connection_ready() {
        ever_connected = true;
        backoff.note_ready();
        flush_waiting_mounts();
    }

    void query_daemon_owner() {
        if (!available()) {
            return;
        }
        dbus::Writer body;
        if (!body.string(kGvfsDaemon)) {
            return;
        }
        const dbus::CallParams params{
            .destination = kBusService,
            .path = kBusPath,
            .interface = kBusService,
            .member = "GetNameOwner",
            .flags = dbus::kNoAutoStart,
        };
        initial_query_pending = true;
        if (connection->call(
                params, body,
                [this, guard = alive](std::expected<dbus::ReceivedMessage, dbus::CallError> reply) {
                    if (!*guard) {
                        return;
                    }
                    if (!reply) {
                        daemon_owner.clear();
                        initial_mounts_known = is_service_unavailable(reply.error());
                        initial_query_pending = false;
                        flush_waiting_mounts();
                        return;
                    }
                    if (reply->header().signature != "s") {
                        daemon_owner.clear();
                        initial_mounts_known = false;
                        initial_query_pending = false;
                        flush_waiting_mounts();
                        return;
                    }
                    dbus::Reader r = reply->reader();
                    const auto owner = r.string();
                    if (!owner || !r.finish() || owner->empty()) {
                        initial_mounts_known = false;
                        initial_query_pending = false;
                        flush_waiting_mounts();
                        return;
                    }
                    daemon_owner.assign(*owner);
                    list_mounts([this, guard](bool ok) {
                        if (!*guard) {
                            return;
                        }
                        initial_mounts_known = ok;
                        initial_query_pending = false;
                        flush_waiting_mounts();
                    });
                })) {
            sync();
        } else {
            initial_query_pending = false;
            flush_waiting_mounts();
        }
    }

    void list_mounts(std::function<void(bool)> after) {
        if (!available()) {
            if (after) {
                after(false);
            }
            return;
        }
        dbus::Writer body;
        if (!body.boolean(true)) {
            if (after) {
                after(false);
            }
            return;
        }
        // Always set kNoAutoStart so passive reads never start gvfsd.
        const dbus::CallParams params{
            .destination = kGvfsDaemon,
            .path = kMountTrackerPath,
            .interface = kMountTracker,
            .member = "ListMounts2",
            .flags = dbus::kNoAutoStart,
        };
        auto finish = std::make_shared<std::function<void(bool)>>(std::move(after));
        const auto sent = connection->call(
            params, body,
            [this, guard = alive,
             finish](std::expected<dbus::ReceivedMessage, dbus::CallError> reply) {
                if (!*guard) {
                    return;
                }
                if (!reply) {
                    if (!is_service_unavailable(reply.error()) &&
                        reply.error().kind != dbus::CallErrorKind::disconnected) {
                        log::warn("gvfs: ListMounts2 failed ({})", reply.error().message);
                    }
                    if (*finish) {
                        (*finish)(false);
                    }
                    return;
                }
                auto parsed = parse_gvfs_mounts(reply->view, gvfs_root);
                if (!parsed) {
                    log::warn("gvfs: malformed ListMounts2 reply ({})", parsed.error().reason);
                    if (*finish) {
                        (*finish)(false);
                    }
                    return;
                }
                if (*parsed != mounts) {
                    mounts = std::move(*parsed);
                    prune_pushes_missing_from_mounts();
                    if (!*guard) {
                        return;
                    }
                    notify_changed();
                    if (!*guard) {
                        return;
                    }
                }
                if (*finish) {
                    (*finish)(true);
                }
            });
        if (!sent) {
            if (*finish) {
                (*finish)(false);
            }
            return;
        }
        sync();
    }

    void connect() {
        dbus::ConnectionOptions options;
        options.default_call_timeout = timeouts.call;
        options.negotiate_unix_fd = false;
        auto conn = dbus::Connection::connect(bus_address, options);
        if (!conn) {
            on_connect_failed(conn.error().reason);
            return;
        }
        connection = std::move(*conn);
        server = std::make_unique<dbus::ObjectServer>(*connection, [this, guard = alive] {
            if (*guard && bus) {
                bus->sync();
            }
        });
        if (const auto matched = add_matches(); !matched) {
            server.reset();
            connection.reset();
            on_connect_failed(matched.error().reason);
            return;
        }
        connection->set_ready_handler([this, guard = alive] {
            if (*guard) {
                on_connection_ready();
            }
        });
        bus = std::make_unique<DbusLoop>(loop, *connection, "gvfs", /*log_loss=*/false);
        bus->set_lost_handler([this, guard = alive] {
            if (*guard) {
                on_bus_lost();
            }
        });
        query_daemon_owner();
    }

    [[nodiscard]] bool is_verified_sender(std::string_view sender) const noexcept {
        return !sender.empty() && ((!daemon_owner.empty() && sender == daemon_owner) ||
                                   std::ranges::contains(verified_senders, sender));
    }

    void release_verification(IncomingPrompt& incoming) noexcept {
        if (incoming.counted) {
            incoming.counted = false;
            if (incoming.epoch == verification_epoch && pending_verifications > 0) {
                --pending_verifications;
            }
        }
    }

    void deny_prompt(IncomingPrompt& incoming) {
        incoming.decided = true;
        release_verification(incoming);
        [[maybe_unused]] const auto err =
            incoming.reply.error(kErrorAccessDenied, "caller is not a gvfs process");
    }

    void verify_and_deliver(std::shared_ptr<IncomingPrompt> incoming) {
        if (is_verified_sender(incoming->sender)) {
            deliver_prompt(std::move(incoming));
            return;
        }
        if (!available() || pending_verifications >= kMaxPendingVerifications) {
            deny_prompt(*incoming);
            return;
        }
        incoming->epoch = verification_epoch;
        incoming->counted = true;
        ++pending_verifications;
        const dbus::CallParams list_params{
            .destination = kBusService,
            .path = kBusPath,
            .interface = kBusService,
            .member = "ListNames",
            .flags = dbus::kNoAutoStart,
        };
        const auto sent = connection->call(
            list_params, [this, guard = alive,
                          incoming](std::expected<dbus::ReceivedMessage, dbus::CallError> reply) {
                if (!*guard) {
                    return;
                }
                if (!reply || reply->header().signature != "as") {
                    deny_prompt(*incoming);
                    return;
                }
                dbus::Reader r = reply->reader();
                if (!r.enter_array()) {
                    deny_prompt(*incoming);
                    return;
                }
                std::vector<std::string> gvfs_names;
                while (!r.at_end()) {
                    const auto name = r.string();
                    if (!name) {
                        deny_prompt(*incoming);
                        return;
                    }
                    if (is_gvfs_well_known_name(*name) &&
                        gvfs_names.size() < kMaxGvfsNamesToCheck) {
                        gvfs_names.emplace_back(*name);
                    }
                }
                if (!r.leave() || !r.finish() || gvfs_names.empty()) {
                    deny_prompt(*incoming);
                    return;
                }

                incoming->remaining = gvfs_names.size();
                for (const std::string& bus_name : gvfs_names) {
                    dbus::Writer body;
                    const dbus::CallParams owner_params{
                        .destination = kBusService,
                        .path = kBusPath,
                        .interface = kBusService,
                        .member = "GetNameOwner",
                        .flags = dbus::kNoAutoStart,
                    };
                    const bool ok =
                        body.string(bus_name) &&
                        connection
                            ->call(
                                owner_params, body,
                                [this, guard, incoming](
                                    std::expected<dbus::ReceivedMessage, dbus::CallError> rep) {
                                    if (!*guard) {
                                        return;
                                    }
                                    const bool last = (--incoming->remaining == 0);
                                    if (incoming->decided) {
                                        if (last) {
                                            release_verification(*incoming);
                                        }
                                        return;
                                    }
                                    if (rep && rep->header().signature == "s") {
                                        dbus::Reader ordr = rep->reader();
                                        const auto owner = ordr.string();
                                        if (owner && ordr.finish() && *owner == incoming->sender) {
                                            incoming->decided = true;
                                            release_verification(*incoming);
                                            if (!std::ranges::contains(verified_senders,
                                                                       incoming->sender)) {
                                                verified_senders.push_back(incoming->sender);
                                            }
                                            deliver_prompt(incoming);
                                            return;
                                        }
                                    }
                                    if (last) {
                                        deny_prompt(*incoming);
                                    }
                                })
                            .has_value();
                    if (!ok) {
                        --incoming->remaining;
                    }
                }
                if (incoming->remaining == 0 && !incoming->decided) {
                    deny_prompt(*incoming);
                    return;
                }
                sync();
            });
        if (!sent) {
            deny_prompt(*incoming);
            return;
        }
        sync();
    }

    void deliver_prompt(std::shared_ptr<IncomingPrompt> incoming) {
        const auto it = pending_mounts.find(incoming->mount_id);
        if (it == pending_mounts.end() || it->second->cancelled || it->second->finished) {
            if (incoming->kind != PromptKind::aborted_signal) {
                if (const auto cit = std::ranges::find(cancelled_mounts, incoming->mount_id,
                                                       &CancelledMount::id);
                    cit != cancelled_mounts.end()) {
                    cit->prompted = true;
                }
            }
            reply_aborted(incoming->kind, incoming->reply, true);
            return;
        }

        PendingMount& op = *it->second;
        if (incoming->kind == PromptKind::aborted_signal) {
            const bool was_open = op.open_prompt != PromptKind::none;
            abort_open_prompt(op);
            if (was_open || op.timer == 0) {
                start_mount_timer(op);
            }
            [[maybe_unused]] const auto sent = incoming->reply.reply();
            return;
        }
        op.prompted = true;
        if (op.open_prompt != PromptKind::none) {
            [[maybe_unused]] const auto sent =
                incoming->reply.error(kErrorFailed, "another prompt is already pending");
            return;
        }

        const bool has_cb = (incoming->kind == PromptKind::password && op.callbacks.on_password) ||
                            (incoming->kind == PromptKind::question && op.callbacks.on_question) ||
                            (incoming->kind == PromptKind::processes && op.callbacks.on_processes);
        if (!has_cb) {
            reply_aborted(incoming->kind, incoming->reply, false);
            return;
        }

        // Pause the server timeout while waiting for the user to respond.
        stop_mount_timer(op);
        op.open_prompt = incoming->kind;
        op.open_reply = std::move(incoming->reply);
        const std::uint64_t gen = ++op.prompt_gen;
        const MountId mount_id = op.id;

        auto find_open = [this, guard = alive, mount_id,
                          gen](PromptKind expected) -> PendingMount* {
            if (!*guard) {
                return nullptr;
            }
            const auto found = pending_mounts.find(mount_id);
            if (found == pending_mounts.end()) {
                return nullptr;
            }
            PendingMount& target = *found->second;
            if (target.cancelled || target.finished || target.open_prompt != expected ||
                target.prompt_gen != gen) {
                return nullptr;
            }
            return &target;
        };

        if (incoming->kind == PromptKind::password) {
            const auto cb = op.callbacks.on_password;
            AnswerPassword answer = [this, find_open,
                                     mount_id](const GvfsPasswordReply& reply_data) -> bool {
                PendingMount* const target = find_open(PromptKind::password);
                if (target == nullptr) {
                    return false;
                }
                if (reply_data.aborted) {
                    cancel_mount(mount_id);
                    return true;
                }
                dbus::MethodReply wire_reply = std::move(target->open_reply);
                target->open_prompt = PromptKind::none;
                ++target->prompt_gen;
                const auto sent = send_password_reply(wire_reply, true, reply_data);
                if (!sent && !wire_reply.answered()) {
                    [[maybe_unused]] const auto err =
                        wire_reply.error(kErrorInvalidArgs, "invalid password encoding");
                }
                start_mount_timer(*target);
                sync();
                return sent.has_value();
            };
            cb(incoming->password_prompt, std::move(answer));
            return;
        }

        const PromptKind expected = incoming->kind;
        AnswerChoice answer = [this, find_open, mount_id,
                               expected](const GvfsChoiceReply& reply_data) -> bool {
            PendingMount* const target = find_open(expected);
            if (target == nullptr) {
                return false;
            }
            if (reply_data.aborted) {
                cancel_mount(mount_id);
                return true;
            }
            dbus::MethodReply wire_reply = std::move(target->open_reply);
            target->open_prompt = PromptKind::none;
            ++target->prompt_gen;
            const auto sent = send_choice_reply(wire_reply, true, reply_data);
            start_mount_timer(*target);
            sync();
            return sent.has_value();
        };
        if (expected == PromptKind::question) {
            const auto cb = op.callbacks.on_question;
            cb(incoming->question_prompt, std::move(answer));
        } else {
            const auto cb = op.callbacks.on_processes;
            cb(incoming->processes_prompt, std::move(answer));
        }
    }

    template <class ParseFn, class AssignFn>
    dbus::MethodHandler make_prompt_handler(MountId mount_id, PromptKind kind, ParseFn parse_fn,
                                            AssignFn assign_fn) {
        return [this, guard = alive, mount_id, kind, parse_fn, assign_fn](
                   const dbus::ReceivedMessage& msg, dbus::MethodReply reply) {
            if (!*guard) {
                return;
            }
            auto parsed = parse_fn(msg.view);
            if (!parsed) {
                [[maybe_unused]] const auto err =
                    reply.error(kErrorInvalidArgs, parsed.error().reason);
                return;
            }
            auto incoming = std::make_shared<IncomingPrompt>();
            incoming->mount_id = mount_id;
            incoming->kind = kind;
            incoming->sender.assign(msg.header().sender);
            assign_fn(*incoming, std::move(*parsed));
            incoming->reply = std::move(reply);
            verify_and_deliver(std::move(incoming));
        };
    }

    std::expected<void, dbus::Error> export_mount_operation(PendingMount& op) {
        const MountId id = op.id;
        dbus::InterfaceSpec iface{
            .name = std::string{kMountOperation},
            .methods =
                {
                    dbus::MethodSpec{
                        .name = "AskPassword",
                        .in_args = {{"message_string", "s"},
                                    {"default_user", "s"},
                                    {"default_domain", "s"},
                                    {"flags_as_int", "u"}},
                        .out_args = {{"handled", "b"},
                                     {"aborted", "b"},
                                     {"password", "s"},
                                     {"username", "s"},
                                     {"domain", "s"},
                                     {"anonymous", "b"},
                                     {"password_save", "u"}},
                        .handler = make_prompt_handler(
                            id, PromptKind::password,
                            [](const dbus::MessageView& v) { return parse_gvfs_ask_password(v); },
                            [](IncomingPrompt& p, GvfsPasswordPrompt v) {
                                p.password_prompt = std::move(v);
                            }),
                    },
                    dbus::MethodSpec{
                        .name = "AskQuestion",
                        .in_args = {{"message_string", "s"}, {"choices", "as"}},
                        .out_args = {{"handled", "b"}, {"aborted", "b"}, {"choice", "u"}},
                        .handler = make_prompt_handler(
                            id, PromptKind::question,
                            [](const dbus::MessageView& v) { return parse_gvfs_ask_question(v); },
                            [](IncomingPrompt& p, GvfsQuestionPrompt v) {
                                p.question_prompt = std::move(v);
                            }),
                    },
                    dbus::MethodSpec{
                        .name = "ShowProcesses",
                        .in_args = {{"message_string", "s"},
                                    {"choices", "as"},
                                    {"processes", "ai"}},
                        .out_args = {{"handled", "b"}, {"aborted", "b"}, {"choice", "u"}},
                        .handler = make_prompt_handler(
                            id, PromptKind::processes,
                            [](const dbus::MessageView& v) { return parse_gvfs_show_processes(v); },
                            [](IncomingPrompt& p, GvfsProcessesPrompt v) {
                                p.processes_prompt = std::move(v);
                            }),
                    },
                    dbus::MethodSpec{
                        .name = "ShowUnmountProgress",
                        .in_args = {{"message_string", "s"},
                                    {"time_left", "x"},
                                    {"bytes_left", "x"}},
                        .out_args = {},
                        .handler =
                            [](const dbus::ReceivedMessage&, dbus::MethodReply reply) {
                                [[maybe_unused]] const auto sent = reply.reply();
                            },
                    },
                    dbus::MethodSpec{
                        .name = "Aborted",
                        .in_args = {},
                        .out_args = {},
                        .handler =
                            [this, guard = alive, id](const dbus::ReceivedMessage& msg,
                                                      dbus::MethodReply reply) {
                                if (!*guard) {
                                    return;
                                }
                                auto incoming = std::make_shared<IncomingPrompt>();
                                incoming->mount_id = id;
                                incoming->kind = PromptKind::aborted_signal;
                                incoming->sender.assign(msg.header().sender);
                                incoming->reply = std::move(reply);
                                verify_and_deliver(std::move(incoming));
                            },
                    },
                },
        };
        return server->add_interface(op.op_path, std::move(iface));
    }

    void refresh_mount_list_for(MountId id, PendingMount& op) {
        op.list_refresh_in_flight = true;
        const GvfsMountSpec spec = op.spec;
        const bool created = op.mount_location_created;
        const bool prompted = op.prompted;
        const bool baseline_known = op.baseline_known;
        const std::vector<MountKey> baseline = op.baseline_mounts;
        list_mounts(
            [this, guard = alive, id, spec, created, prompted, baseline_known, baseline](bool ok) {
                if (!*guard) {
                    return;
                }
                const auto found_op = pending_mounts.find(id);
                if (found_op == pending_mounts.end()) {
                    if (ok && created && prompted) {
                        if (const GvfsMount* const stale =
                                find_cleanup_mount(spec, baseline_known, baseline);
                            stale != nullptr && !has_active_mount_for(*stale)) {
                            send_unmount_raw(stale->dbus_id, stale->object_path, {});
                        }
                    }
                    return;
                }
                found_op->second->list_refresh_in_flight = false;
                complete_mount_from_list(id, /*allow_refresh=*/false);
            });
    }

    void complete_mount_from_list(MountId id, bool allow_refresh) {
        const auto it = pending_mounts.find(id);
        if (it == pending_mounts.end() || it->second->cancelled || it->second->finished) {
            return;
        }
        PendingMount& op = *it->second;
        if (const GvfsMount* const found = find_matching_mount(op.spec); found != nullptr) {
            if (!found->fuse_mountpoint.empty()) {
                const bool in_baseline =
                    op.baseline_known &&
                    std::ranges::any_of(op.baseline_mounts, [&](const MountKey& key) {
                        return key.dbus_id == found->dbus_id &&
                               key.object_path == found->object_path;
                    });
                finish_mount(
                    id,
                    GvfsMountResult{.mount = *found,
                                    .folder = resolve_mount_folder(*found, op.spec, op.path),
                                    .created = op.mount_location_created && !in_baseline},
                    {});
                return;
            }
            if (allow_refresh) {
                refresh_mount_list_for(id, op);
                return;
            }
            if (op.fuse_retries < timeouts.fuse_retry_attempts) {
                ++op.fuse_retries;
                stop_fuse_timer(op);
                op.fuse_timer = loop.add_timer(
                    timeouts.fuse_retry_interval, std::chrono::milliseconds{0},
                    [this, guard = alive, id] {
                        if (!*guard) {
                            return;
                        }
                        const auto found_op = pending_mounts.find(id);
                        if (found_op == pending_mounts.end() || found_op->second->cancelled ||
                            found_op->second->finished) {
                            return;
                        }
                        found_op->second->fuse_timer = 0;
                        refresh_mount_list_for(id, *found_op->second);
                    });
                return;
            }
            finish_mount(id, {},
                         GvfsError{GvfsErrorKind::no_fuse, core::tr("gvfs-fuse is not available")});
            return;
        }
        if (!allow_refresh) {
            finish_mount(
                id, {}, GvfsError{GvfsErrorKind::other, core::tr("Could not find mounted folder")});
            return;
        }
        refresh_mount_list_for(id, op);
    }

    void handle_late_cancelled_reply(MountId id, bool succeeded) {
        const auto it = std::ranges::find(cancelled_mounts, id, &CancelledMount::id);
        if (it == cancelled_mounts.end()) {
            return;
        }
        const GvfsMountSpec spec = it->spec;
        const bool baseline_known = it->baseline_known;
        const std::vector<MountKey> baseline = it->baseline_mounts;
        const bool prompted = it->prompted;
        cancelled_mounts.erase(it);

        if (!succeeded || !prompted || !baseline_known) {
            return;
        }
        if (const GvfsMount* const found = find_cleanup_mount(spec, baseline_known, baseline);
            found != nullptr) {
            if (!has_active_mount_for(*found)) {
                send_unmount_raw(found->dbus_id, found->object_path, {});
            }
            return;
        }
        list_mounts([this, guard = alive, spec, baseline_known, baseline](bool ok) {
            if (!*guard || !ok) {
                return;
            }
            if (const GvfsMount* const found = find_cleanup_mount(spec, baseline_known, baseline);
                found != nullptr && !has_active_mount_for(*found)) {
                send_unmount_raw(found->dbus_id, found->object_path, {});
            }
        });
    }

    void send_mount_location(PendingMount& op) {
        op.waiting_for_bus = false;
        op.baseline_known = initial_mounts_known;
        op.baseline_mounts = op.baseline_known ? snapshot_mount_keys() : std::vector<MountKey>{};
        if (!op.retried_after_cancel) {
            op.allow_cancel_retry = consume_recent_cancel_match(op.spec);
        }
        const MountId id = op.id;
        auto fail_local = [&](std::string_view reason) {
            finish_mount(id, {}, GvfsError{GvfsErrorKind::other, std::string{reason}});
        };

        if (!available() || !server) {
            finish_mount(id, {},
                         GvfsError{GvfsErrorKind::no_gvfs, core::tr("gvfs is not available")});
            return;
        }
        const auto rand_path = make_random_op_path();
        if (!rand_path) {
            fail_local(rand_path.error().reason);
            return;
        }
        op.op_path = *rand_path;
        if (const auto exported = export_mount_operation(op); !exported) {
            op.op_path.clear();
            fail_local(exported.error().reason);
            return;
        }

        dbus::Writer body;
        static_cast<void>(write_gvfs_mount_spec(body, op.spec));
        static_cast<void>(body.open_struct());
        static_cast<void>(body.string(connection->unique_name()));
        static_cast<void>(body.object_path(op.op_path));
        if (const auto ok = body.close(); !ok) {
            fail_local(ok.error().reason);
            return;
        }

        // flags = 0 (without kNoAutoStart) so MountLocation activates gvfsd on first use.
        const dbus::CallParams params{
            .destination = kGvfsDaemon,
            .path = kMountTrackerPath,
            .interface = kMountTracker,
            .member = "MountLocation",
            .flags = 0,
            .timeout = kDbusMountCallTimeout,
        };
        const auto sent = connection->call(
            params, body,
            [this, guard = alive, id](std::expected<dbus::ReceivedMessage, dbus::CallError> reply) {
                if (!*guard) {
                    return;
                }
                const auto it = pending_mounts.find(id);
                if (it == pending_mounts.end()) {
                    handle_late_cancelled_reply(id, reply.has_value());
                    return;
                }
                if (reply || is_already_mounted(reply.error())) {
                    PendingMount& done_op = *it->second;
                    done_op.mount_location_done = true;
                    done_op.mount_location_created = reply.has_value();
                    abort_open_prompt(done_op);
                    remove_op_object(done_op);
                    complete_mount_from_list(id, /*allow_refresh=*/true);
                    return;
                }
                const GvfsError err = classify_mount_error(reply.error(), it->second->spec);
                PendingMount& failed_op = *it->second;
                if (failed_op.allow_cancel_retry && !failed_op.prompted &&
                    !failed_op.retried_after_cancel && err.kind != GvfsErrorKind::no_gvfs &&
                    err.kind != GvfsErrorKind::no_backend &&
                    err.kind != GvfsErrorKind::invalid_uri) {
                    failed_op.allow_cancel_retry = false;
                    failed_op.retried_after_cancel = true;
                    abort_open_prompt(failed_op);
                    remove_op_object(failed_op);
                    start_mount_timer(failed_op);
                    send_mount_location(failed_op);
                    return;
                }
                finish_mount(id, {}, err);
            });
        if (!sent) {
            fail_local(sent.error().reason);
            return;
        }
        sync();
    }

    MountId start_mount(const GvfsMountSpec& spec, std::string_view path, MountCallbacks callbacks,
                        MountDone done) {
        if (spec.type() == "smb-server") {
            if (done) {
                done({}, GvfsError{
                             GvfsErrorKind::invalid_uri,
                             core::tr("SMB address needs a share name, e.g. smb://server/share")});
            }
            return 0;
        }
        if (!available()) {
            if (done) {
                done({}, GvfsError{GvfsErrorKind::no_gvfs, core::tr("gvfs is not available")});
            }
            return 0;
        }
        if (!is_valid_mount_spec(spec) || path.size() > kMaxGvfsTextBytes ||
            has_control_bytes(path)) {
            if (done) {
                done({},
                     GvfsError{GvfsErrorKind::invalid_uri, core::tr("Invalid network address")});
            }
            return 0;
        }

        auto op = std::make_unique<PendingMount>();
        op->id = next_mount_id++;
        op->spec = spec;
        op->path = path.empty() ? std::string{"/"} : canonicalize_path_text(path);
        op->callbacks = std::move(callbacks);
        op->done = std::move(done);

        const MountId id = op->id;
        PendingMount* const raw = op.get();
        pending_mounts.emplace(id, std::move(op));
        start_mount_timer(*raw);

        if (!connection->ready() || initial_query_pending) {
            raw->waiting_for_bus = true;
            return id;
        }
        send_mount_location(*raw);
        return pending_mounts.contains(id) ? id : 0;
    }

    void send_unmount_raw(std::string_view dbus_id, std::string_view object_path, Done done) {
        if (!available()) {
            if (done) {
                done(GvfsError{GvfsErrorKind::no_gvfs, core::tr("gvfs is not available")});
            }
            return;
        }
        // Pass dummy mount source ("", "/") and flags = 0 (G_MOUNT_UNMOUNT_NONE): gvfs immediately
        // returns G_IO_ERROR_BUSY when files are open instead of forcing or prompting.
        dbus::Writer body;
        static_cast<void>(body.string(""));
        static_cast<void>(body.object_path("/"));
        if (!body.uint32(0U)) {
            if (done) {
                done(GvfsError{GvfsErrorKind::other, "failed to encode Unmount"});
            }
            return;
        }
        const dbus::CallParams params{
            .destination = dbus_id,
            .path = object_path,
            .interface = kMountIface,
            .member = "Unmount",
            .flags = dbus::kNoAutoStart,
        };
        auto finish = std::make_shared<Done>(std::move(done));
        const auto sent = connection->call(
            params, body,
            [guard = alive, finish](std::expected<dbus::ReceivedMessage, dbus::CallError> reply) {
                if (!*guard || !*finish) {
                    return;
                }
                (*finish)((reply || is_not_mounted_or_gone(reply.error()))
                              ? GvfsError{}
                              : classify_unmount_error(reply.error()));
            });
        if (!sent) {
            if (*finish) {
                (*finish)(GvfsError{GvfsErrorKind::other, std::string{sent.error().reason}});
            }
            return;
        }
        sync();
    }

    void notify_cleanups_changed() const {
        if (cleanups_changed) {
            const std::function<void()> cb = cleanups_changed;
            cb();
        }
    }

    [[nodiscard]] std::size_t pending_cleanups() const noexcept {
        std::size_t count = 0;
        for (const auto& [id, op] : pending_pushes) {
            if (op->abandoned) {
                ++count;
            }
        }
        return count;
    }

    [[nodiscard]] std::vector<std::pair<std::string, std::string>> pending_push_mounts() const {
        std::vector<std::pair<std::string, std::string>> out;
        for (const auto& [id, op] : pending_pushes) {
            if (op->dbus_id.empty() || op->object_path.empty()) {
                continue;
            }
            const std::pair<std::string, std::string> key{op->dbus_id, op->object_path};
            if (std::ranges::find(out, key) == out.end()) {
                out.push_back(key);
            }
        }
        return out;
    }

    void stop_push_timer(PendingPush& op) const {
        if (op.timer != 0) {
            loop.remove(op.timer);
            op.timer = 0;
        }
    }

    void remove_push_progress(PendingPush& op) const {
        if (server && !op.progress_path.empty()) {
            server->remove_object(op.progress_path);
            op.progress_path.clear();
        }
    }

    void start_push_timer(PendingPush& op, std::chrono::milliseconds limit) {
        stop_push_timer(op);
        const PushId id = op.id;
        op.timer = loop.add_timer(limit, std::chrono::milliseconds{0}, [this, guard = alive, id] {
            if (*guard) {
                abandon_push(id,
                             GvfsError{GvfsErrorKind::timeout, core::tr("Server did not respond")});
            }
        });
    }

    void send_daemon_cancel(std::string_view dbus_id, std::uint32_t serial) const {
        if (!available() || dbus_id.empty() || serial == 0) {
            return;
        }
        dbus::Writer body;
        if (!body.uint32(serial)) {
            return;
        }
        dbus::Header hdr{};
        hdr.type = dbus::MessageType::method_call;
        hdr.flags = dbus::kNoReplyExpected | dbus::kNoAutoStart;
        hdr.destination = dbus_id;
        hdr.path = kGvfsDaemonPath;
        hdr.interface = kGvfsDaemon;
        hdr.member = "Cancel";
        [[maybe_unused]] const auto sent = connection->send(hdr, body);
        sync();
    }

    void finish_push(PushId id, const GvfsError& error, bool background_cleanup) {
        const auto it = pending_pushes.find(id);
        if (it == pending_pushes.end()) {
            return;
        }
        std::unique_ptr<PendingPush> op = std::move(it->second);
        pending_pushes.erase(it);
        stop_push_timer(*op);
        remove_push_progress(*op);
        op->source_fd.reset();
        if (op->on_done) {
            const PushDone done = std::move(op->on_done);
            done(error, background_cleanup);
        }
    }

    void abandon_push(PushId id, const GvfsError& error) {
        const auto it = pending_pushes.find(id);
        if (it == pending_pushes.end()) {
            return;
        }
        PendingPush& op = *it->second;
        if (op.abandoned || op.cleaning) {
            return;
        }
        stop_push_timer(op);
        remove_push_progress(op);
        if (!op.sent) {
            finish_push(id, error, false);
            return;
        }
        send_daemon_cancel(op.dbus_id, op.call_serial);
        op.abandoned = true;
        op.on_progress = nullptr;
        const PushDone done = std::move(op.on_done);
        const std::shared_ptr<bool> guard = alive;
        notify_cleanups_changed();
        if (*guard && done) {
            done(error, true);
        }
    }

    void fail_all_pending_pushes(const GvfsError& error) {
        if (pending_pushes.empty()) {
            return;
        }
        const std::shared_ptr<bool> guard = alive;
        std::vector<PushDone> to_notify;
        bool cleanups_dropped = false;
        for (auto it = pending_pushes.begin(); it != pending_pushes.end();) {
            PendingPush& op = *it->second;
            stop_push_timer(op);
            remove_push_progress(op);
            op.source_fd.reset();
            if (op.abandoned) {
                if (op.cleaning) {
                    ++it;
                    continue;
                }
                cleanups_dropped = true;
                it = pending_pushes.erase(it);
                continue;
            }
            if (op.on_done) {
                to_notify.push_back(std::move(op.on_done));
            }
            it = pending_pushes.erase(it);
        }
        if (cleanups_dropped) {
            notify_cleanups_changed();
            if (!*guard) {
                return;
            }
        }
        for (const PushDone& done : to_notify) {
            done(error, false);
            if (!*guard) {
                return;
            }
        }
    }

    void fail_pushes_for_mount(std::string_view dbus_id, std::string_view object_path,
                               const std::filesystem::path& mount_point) {
        if (pending_pushes.empty()) {
            return;
        }
        const std::shared_ptr<bool> guard = alive;
        std::vector<PushDone> to_notify;
        bool cleanups_dropped = false;
        for (auto it = pending_pushes.begin(); it != pending_pushes.end();) {
            PendingPush& op = *it->second;
            const bool matches =
                (op.sent && op.dbus_id == dbus_id && op.object_path == object_path) ||
                (!mount_point.empty() && op.mount_point == mount_point);
            if (!matches) {
                ++it;
                continue;
            }
            if (op.cleaning) {
                ++it;
                continue;
            }
            stop_push_timer(op);
            remove_push_progress(op);
            if (connection && op.call_serial != 0) {
                connection->cancel_call(op.call_serial);
            }
            op.source_fd.reset();
            if (op.abandoned) {
                cleanups_dropped = true;
            } else if (op.on_done) {
                to_notify.push_back(std::move(op.on_done));
            }
            it = pending_pushes.erase(it);
        }
        if (cleanups_dropped) {
            notify_cleanups_changed();
            if (!*guard) {
                return;
            }
        }
        const GvfsError err{GvfsErrorKind::no_gvfs, core::tr("Share was disconnected")};
        for (const PushDone& done : to_notify) {
            done(err, false);
            if (!*guard) {
                return;
            }
        }
    }

    void prune_pushes_missing_from_mounts() {
        if (pending_pushes.empty()) {
            return;
        }
        const std::shared_ptr<bool> guard = alive;
        std::vector<PushDone> to_notify;
        bool cleanups_dropped = false;
        for (auto it = pending_pushes.begin(); it != pending_pushes.end();) {
            PendingPush& op = *it->second;
            if (!op.sent || op.cleaning) {
                ++it;
                continue;
            }
            const bool still_present = std::ranges::any_of(mounts, [&](const GvfsMount& m) {
                return m.dbus_id == op.dbus_id && m.object_path == op.object_path;
            });
            if (still_present) {
                ++it;
                continue;
            }
            stop_push_timer(op);
            remove_push_progress(op);
            if (connection && op.call_serial != 0) {
                connection->cancel_call(op.call_serial);
            }
            op.source_fd.reset();
            if (op.abandoned) {
                cleanups_dropped = true;
            } else if (op.on_done) {
                to_notify.push_back(std::move(op.on_done));
            }
            it = pending_pushes.erase(it);
        }
        if (cleanups_dropped) {
            notify_cleanups_changed();
            if (!*guard) {
                return;
            }
        }
        const GvfsError err{GvfsErrorKind::no_gvfs, core::tr("Share was disconnected")};
        for (const PushDone& done : to_notify) {
            done(err, false);
            if (!*guard) {
                return;
            }
        }
    }

    void abandon_cleanups() {
        bool dropped = false;
        for (auto it = pending_pushes.begin(); it != pending_pushes.end();) {
            PendingPush& op = *it->second;
            if (!op.abandoned) {
                ++it;
                continue;
            }
            stop_push_timer(op);
            remove_push_progress(op);
            if (connection && op.call_serial != 0) {
                connection->cancel_call(op.call_serial);
            }
            op.source_fd.reset();
            it = pending_pushes.erase(it);
            dropped = true;
        }
        if (dropped) {
            notify_cleanups_changed();
        }
    }

    void on_push_progress(PushId id, std::uint64_t current) {
        const auto it = pending_pushes.find(id);
        if (it == pending_pushes.end()) {
            return;
        }
        PendingPush& op = *it->second;
        if (op.abandoned || op.cleaning) {
            return;
        }
        op.saw_progress = true;
        if (!op.all_sent) {
            if (op.size == 0 || current >= op.size) {
                op.all_sent = true;
                op.last_raw_current = current;
                start_push_timer(op, timeouts.push_finish);
            } else if (current > op.last_raw_current) {
                op.last_raw_current = current;
                start_push_timer(op, timeouts.push_stall);
            } else if (current < op.last_raw_current && op.restarts < kMaxPushRestarts) {
                ++op.restarts;
                op.last_raw_current = current;
                start_push_timer(op, timeouts.push_stall);
            }
        } else if (current < op.size && current < op.last_raw_current &&
                   op.restarts < kMaxPushRestarts) {
            ++op.restarts;
            op.all_sent = false;
            op.last_raw_current = current;
            start_push_timer(op, timeouts.push_stall);
        }
        const std::uint64_t clamped = std::min(current, op.size);
        if (clamped > op.max_reported) {
            op.max_reported = clamped;
            if (op.on_progress) {
                const PushProgress cb = op.on_progress;
                cb(clamped, op.size);
            }
        }
    }

    std::expected<void, dbus::Error> export_push_progress(PendingPush& op) {
        const PushId id = op.id;
        dbus::InterfaceSpec iface{
            .name = std::string{kProgressIface},
            .methods =
                {
                    dbus::MethodSpec{
                        .name = "Progress",
                        .in_args = {{"current", "t"}, {"total", "t"}},
                        .out_args = {},
                        .handler =
                            [this, guard = alive, id](const dbus::ReceivedMessage& msg,
                                                      dbus::MethodReply reply) {
                                if (!*guard) {
                                    return;
                                }
                                const auto it = pending_pushes.find(id);
                                if (it == pending_pushes.end() || it->second->abandoned ||
                                    it->second->cleaning) {
                                    [[maybe_unused]] const auto ok = reply.reply();
                                    return;
                                }
                                const PendingPush& push = *it->second;
                                if (msg.header().sender != push.dbus_id) {
                                    [[maybe_unused]] const auto err = reply.error(
                                        kErrorAccessDenied, "caller is not the mount owner");
                                    return;
                                }
                                dbus::Reader reader = msg.reader();
                                const auto current = reader.uint64();
                                const auto total = reader.uint64();
                                if (!current || !total || !reader.finish()) {
                                    [[maybe_unused]] const auto err = reply.error(
                                        kErrorInvalidArgs, "invalid Progress arguments");
                                    return;
                                }
                                [[maybe_unused]] const auto ok = reply.reply();
                                on_push_progress(id, *current);
                            },
                    },
                },
        };
        return server->add_interface(op.progress_path, std::move(iface));
    }

    void handle_late_push_reply(PushId id, bool skip_unlink) {
        const auto it = pending_pushes.find(id);
        if (it == pending_pushes.end()) {
            return;
        }
        PendingPush& op = *it->second;
        op.source_fd.reset();
        if (skip_unlink || !cleanup_runner || !is_safe_temp_part(op.part_path, op.mount_point)) {
            pending_pushes.erase(it);
            notify_cleanups_changed();
            return;
        }
        op.cleaning = true;
        const std::filesystem::path to_remove = op.part_path;
        cleanup_runner(to_remove, [this, guard = alive, id] {
            if (!*guard) {
                return;
            }
            if (pending_pushes.erase(id) > 0) {
                notify_cleanups_changed();
            }
        });
    }

    void send_push(PendingPush& op) {
        op.waiting_for_bus = false;
        const PushId id = op.id;
        auto fallback = [&] {
            finish_push(
                id, GvfsError{GvfsErrorKind::not_supported, core::tr("Operation not supported")},
                false);
        };
        if (!available() || !server) {
            fallback();
            return;
        }
        const auto found = std::ranges::find_if(mounts, [&](const GvfsMount& m) {
            const std::string_view type = m.spec.type();
            return !m.fuse_mountpoint.empty() && m.fuse_mountpoint == op.mount_point &&
                   (type == "dav" || type == "davs");
        });
        if (found == mounts.end()) {
            fallback();
            return;
        }
        op.dbus_id = found->dbus_id;
        op.object_path = found->object_path;

        const auto rand_path = make_random_path(kPushPathPrefix);
        if (!rand_path) {
            finish_push(id, GvfsError{GvfsErrorKind::other, std::string{rand_path.error().reason}},
                        false);
            return;
        }
        op.progress_path = *rand_path;
        if (const auto exported = export_push_progress(op); !exported) {
            op.progress_path.clear();
            finish_push(id, GvfsError{GvfsErrorKind::other, std::string{exported.error().reason}},
                        false);
            return;
        }

        const std::string local_path =
            std::format("/proc/{}/fd/{}", ::getpid(), op.source_fd.get());
        dbus::Writer body;
        static_cast<void>(write_nul_bytes(body, op.remote_path));
        static_cast<void>(write_nul_bytes(body, local_path));
        static_cast<void>(body.boolean(true));
        static_cast<void>(body.uint32(0U));
        static_cast<void>(body.object_path(op.progress_path));
        if (const auto ok = body.boolean(false); !ok) {
            finish_push(id, GvfsError{GvfsErrorKind::other, std::string{ok.error().reason}}, false);
            return;
        }

        const dbus::CallParams params{
            .destination = op.dbus_id,
            .path = op.object_path,
            .interface = kMountIface,
            .member = "Push",
            .flags = dbus::kNoAutoStart,
            .timeout = kDbusPushCallTimeout,
        };
        const auto sent = connection->call(
            params, body,
            [this, guard = alive, id](std::expected<dbus::ReceivedMessage, dbus::CallError> reply) {
                if (!*guard) {
                    return;
                }
                const auto it = pending_pushes.find(id);
                if (it == pending_pushes.end()) {
                    return;
                }
                if (it->second->abandoned) {
                    const bool skip_unlink =
                        !reply && classify_push_error(reply.error()).kind == GvfsErrorKind::exists;
                    handle_late_push_reply(id, skip_unlink);
                    return;
                }
                if (reply) {
                    finish_push(id, {}, false);
                    return;
                }
                GvfsError err = classify_push_error(reply.error());
                if (err.kind == GvfsErrorKind::not_supported && it->second->saw_progress) {
                    err.kind = GvfsErrorKind::other;
                }
                finish_push(id, err, false);
            });
        if (!sent) {
            finish_push(id, GvfsError{GvfsErrorKind::other, std::string{sent.error().reason}},
                        false);
            return;
        }
        op.call_serial = *sent;
        op.sent = true;
        start_push_timer(op, timeouts.push_stall);
        sync();
    }

    void flush_waiting_pushes() {
        if (!available() || !connection->ready() || initial_query_pending) {
            return;
        }
        std::vector<PushId> ready_ids;
        for (const auto& [id, op] : pending_pushes) {
            if (op->waiting_for_bus && !op->abandoned) {
                ready_ids.push_back(id);
            }
        }
        const std::shared_ptr<bool> guard = alive;
        for (const PushId id : ready_ids) {
            if (!*guard) {
                return;
            }
            if (const auto it = pending_pushes.find(id);
                it != pending_pushes.end() && it->second->waiting_for_bus) {
                send_push(*it->second);
            }
        }
    }

    PushId start_push(PushRequest request, PushProgress progress, PushDone done) {
        auto fallback = [&] -> PushId {
            if (done) {
                done(GvfsError{GvfsErrorKind::not_supported, core::tr("Operation not supported")},
                     false);
            }
            return 0;
        };
        if (!available() || !request.source_fd || request.mount_point.empty() ||
            request.remote_path.empty() || !request.remote_path.starts_with('/') ||
            request.remote_path.size() > kMaxGvfsTextBytes || request.remote_path.contains('\0')) {
            return fallback();
        }
        auto op = std::make_unique<PendingPush>();
        op->id = next_push_id++;
        op->mount_point = std::move(request.mount_point);
        op->remote_path = std::move(request.remote_path);
        op->part_path = std::move(request.part_path);
        op->source_fd = std::move(request.source_fd);
        op->size = request.size;
        op->on_progress = std::move(progress);
        op->on_done = std::move(done);

        const PushId id = op->id;
        PendingPush* const raw = op.get();
        pending_pushes.emplace(id, std::move(op));

        if (!connection->ready() || initial_query_pending) {
            raw->waiting_for_bus = true;
            start_push_timer(*raw, timeouts.call);
            return id;
        }
        send_push(*raw);
        return pending_pushes.contains(id) ? id : 0;
    }
};

Gvfs::Gvfs(core::EventLoop& loop, std::function<void()> changed)
    : impl_{std::make_unique<Impl>(loop, std::move(changed), default_gvfs_root(),
                                   kDefaultReconnectInitial, kDefaultReconnectMax, Timeouts{})} {
    const std::expected<dbus::Address, dbus::Error> address = dbus::session_bus_address();
    if (!address) {
        impl_->log_unavailable(address.error().reason);
        return;
    }
    impl_->bus_address = *address;
    impl_->connect();
}

Gvfs::Gvfs(core::EventLoop& loop, std::function<void()> changed, const dbus::Address& bus_address,
           std::filesystem::path gvfs_root, std::chrono::milliseconds reconnect_initial,
           std::chrono::milliseconds reconnect_max, Timeouts timeouts)
    : impl_{std::make_unique<Impl>(loop, std::move(changed), std::move(gvfs_root),
                                   reconnect_initial, reconnect_max, timeouts)} {
    impl_->bus_address = bus_address;
    impl_->connect();
}

Gvfs::~Gvfs() = default;

bool Gvfs::available() const noexcept { return impl_->available(); }

const std::vector<GvfsMount>& Gvfs::mounts() const noexcept { return impl_->mounts; }

Gvfs::MountId Gvfs::mount(std::string_view uri, MountCallbacks callbacks, MountDone done) {
    const auto parsed = parse_gvfs_uri(uri);
    if (!parsed) {
        if (done) {
            done({}, parsed.error());
        }
        return 0;
    }
    return impl_->start_mount(parsed->spec, parsed->path, std::move(callbacks), std::move(done));
}

Gvfs::MountId Gvfs::mount(const GvfsMountSpec& spec, std::string_view path,
                          MountCallbacks callbacks, MountDone done) {
    return impl_->start_mount(spec, path, std::move(callbacks), std::move(done));
}

void Gvfs::cancel_mount(MountId id) { impl_->cancel_mount(id); }

void Gvfs::unmount(std::string_view dbus_id, std::string_view object_path, Done done) {
    const auto it = std::ranges::find_if(impl_->mounts, [&](const GvfsMount& m) {
        return m.dbus_id == dbus_id && m.object_path == object_path;
    });
    if (it == impl_->mounts.end()) {
        if (done) {
            done({});
        }
        return;
    }
    impl_->send_unmount_raw(it->dbus_id, it->object_path, std::move(done));
}

void Gvfs::unmount(const std::filesystem::path& fuse_mountpoint, Done done) {
    const auto it = std::ranges::find_if(impl_->mounts, [&](const GvfsMount& m) {
        return !m.fuse_mountpoint.empty() && m.fuse_mountpoint == fuse_mountpoint;
    });
    if (it == impl_->mounts.end()) {
        if (done) {
            done({});
        }
        return;
    }
    impl_->send_unmount_raw(it->dbus_id, it->object_path, std::move(done));
}

void Gvfs::set_cleanup_hooks(CleanupRunner runner, std::function<void()> changed) {
    impl_->cleanup_runner = std::move(runner);
    impl_->cleanups_changed = std::move(changed);
}

Gvfs::PushId Gvfs::push(PushRequest request, PushProgress progress, PushDone done) {
    return impl_->start_push(std::move(request), std::move(progress), std::move(done));
}

void Gvfs::cancel_push(PushId id) {
    impl_->abandon_push(id, GvfsError{GvfsErrorKind::cancelled, core::tr("Cancelled")});
}

std::size_t Gvfs::pending_cleanups() const noexcept { return impl_->pending_cleanups(); }

std::vector<std::pair<std::string, std::string>> Gvfs::pending_push_mounts() const {
    return impl_->pending_push_mounts();
}

void Gvfs::abandon_cleanups() { impl_->abandon_cleanups(); }

std::vector<fs::Place> with_gvfs_mounts(std::vector<fs::Place> places,
                                        std::span<const GvfsMount> mounts) {
    for (fs::Place& place : places) {
        if (place.network.uri.empty()) {
            continue;
        }
        place.path.clear();
        place.disk.mounted = false;
        place.network.mounted = false;
        place.network.mount_point.clear();
        place.network.dbus_id.clear();
        place.network.object_path.clear();

        const auto parsed = parse_gvfs_uri(place.network.uri);
        if (!parsed) {
            continue;
        }
        const GvfsMount* matched = nullptr;
        for (const GvfsMount& m : mounts) {
            if (!m.fuse_mountpoint.empty() && mount_matches_spec(m, parsed->spec)) {
                matched = &m;
                break;
            }
        }
        if (matched == nullptr) {
            for (const GvfsMount& m : mounts) {
                if (!m.fuse_mountpoint.empty() && mount_matches_spec_relaxed(m, parsed->spec)) {
                    matched = &m;
                    break;
                }
            }
        }
        if (matched == nullptr) {
            continue;
        }
        place.network.mounted = true;
        place.network.mount_point = matched->fuse_mountpoint;
        place.path = resolve_mount_folder(*matched, parsed->spec, parsed->path);
        place.network.dbus_id = matched->dbus_id;
        place.network.object_path = matched->object_path;
        place.disk.mounted = true;
    }
    return places;
}

LazyGvfs::LazyGvfs(core::EventLoop& loop, std::function<void()> changed)
    : loop_{loop}, changed_{std::move(changed)} {}

LazyGvfs::LazyGvfs(core::EventLoop& loop, std::function<void()> changed,
                   const dbus::Address& bus_address, std::filesystem::path gvfs_root,
                   std::chrono::milliseconds reconnect_initial,
                   std::chrono::milliseconds reconnect_max, Gvfs::Timeouts timeouts)
    : loop_{loop},
      changed_{std::move(changed)},
      explicit_bus_{true},
      bus_address_{bus_address},
      gvfs_root_{std::move(gvfs_root)},
      reconnect_initial_{reconnect_initial},
      reconnect_max_{reconnect_max},
      timeouts_{timeouts} {}

LazyGvfs::~LazyGvfs() { *alive_ = false; }

Gvfs& LazyGvfs::ensure() {
    if (!client_) {
        if (explicit_bus_) {
            client_ = std::make_unique<Gvfs>(loop_, changed_, bus_address_, gvfs_root_,
                                             reconnect_initial_, reconnect_max_, timeouts_);
        } else {
            client_ = std::make_unique<Gvfs>(loop_, changed_);
        }
        if (cleanup_runner_ || cleanups_changed_) {
            client_->set_cleanup_hooks(cleanup_runner_, cleanups_changed_);
        }
    }
    return *client_;
}

std::vector<fs::Place> LazyGvfs::apply(std::vector<fs::Place> places) {
    const bool has_gvfs_place = std::ranges::any_of(
        places, [](const fs::Place& place) { return !place.network.uri.empty(); });
    if (!has_gvfs_place) {
        return places;
    }
    return with_gvfs_mounts(std::move(places), ensure().mounts());
}

Gvfs::MountId LazyGvfs::mount(std::string_view uri, Gvfs::MountCallbacks callbacks,
                              Gvfs::MountDone done) {
    if (const auto parsed = parse_gvfs_uri(uri); !parsed) {
        if (done) {
            done({}, parsed.error());
        }
        return 0;
    }
    return ensure().mount(uri, std::move(callbacks), std::move(done));
}

void LazyGvfs::cancel_mount(Gvfs::MountId id) {
    if (client_) {
        client_->cancel_mount(id);
    }
}

void LazyGvfs::unmount(std::string_view dbus_id, std::string_view object_path, Gvfs::Done done) {
    if (!client_) {
        if (done) {
            done({});
        }
        return;
    }
    client_->unmount(dbus_id, object_path, std::move(done));
}

void LazyGvfs::set_cleanup_hooks(Gvfs::CleanupRunner runner, std::function<void()> changed) {
    cleanup_runner_ = std::move(runner);
    cleanups_changed_ = std::move(changed);
    if (client_) {
        client_->set_cleanup_hooks(cleanup_runner_, cleanups_changed_);
    }
}

std::size_t LazyGvfs::pending_cleanups() const noexcept {
    return client_ ? client_->pending_cleanups() : 0;
}

std::vector<std::pair<std::string, std::string>> LazyGvfs::pending_push_mounts() const {
    return client_ ? client_->pending_push_mounts()
                   : std::vector<std::pair<std::string, std::string>>{};
}

void LazyGvfs::abandon_cleanups() {
    if (client_) {
        client_->abandon_cleanups();
    }
}

}  // namespace nordend::platform
