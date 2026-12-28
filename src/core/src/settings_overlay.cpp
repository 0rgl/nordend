#include "nordend/core/settings_overlay.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <fcntl.h>
#include <filesystem>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <sys/file.h>
#include <sys/stat.h>
#include <system_error>
#include <thread>
#include <toml++/toml.hpp>
#include <unistd.h>
#include <utility>
#include <vector>

#include "nordend/core/config.hpp"
#include "nordend/core/config_keys.hpp"
#include "nordend/core/file.hpp"
#include "nordend/core/utf8.hpp"

namespace nordend::core {
namespace {

constexpr std::string_view kOverlayHeader =
    "# Written by Nordend's settings panel. Values here override config.toml.\n"
    "# Use Reset in the settings panel to remove overrides.\n";

bool has_control_char(std::string_view text) noexcept {
    return std::ranges::any_of(text, [](char c) {
        const auto byte = static_cast<unsigned char>(c);
        return byte < 0x20U || byte == 0x7FU;
    });
}

std::string key_label(const ConfigKey& key) {
    if (key.name.empty()) {
        return std::string{key.section};
    }
    return std::format("{}.{}", key.section, key.name);
}

const char* node_type_name(const toml::node& node) noexcept {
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

// TOML basic string for validated UTF-8 text without control characters.
std::string toml_basic_string(std::string_view text) {
    std::string out;
    out.reserve(text.size() + 2);
    out.push_back('"');
    for (const char c : text) {
        if (c == '"' || c == '\\') {
            out.push_back('\\');
        }
        out.push_back(c);
    }
    out.push_back('"');
    return out;
}

// Shortest exact round-trip representation formatted as a TOML float.
std::string format_toml_float(double value) {
    const double normalized = value == 0.0 ? 0.0 : value;
    std::array<char, 64> buffer{};
    const auto [ptr, ec] = std::to_chars(buffer.data(), buffer.data() + buffer.size(), normalized);
    std::string out =
        ec == std::errc{} ? std::string{buffer.data(), ptr} : std::format("{}", normalized);
    if (!out.contains('.') && !out.contains('e') && !out.contains('E')) {
        out += ".0";
    }
    return out;
}

std::string format_enum_choices(const ConfigKey& key) {
    std::string choices;
    std::size_t index = 0;
    for (const std::string_view allowed : key.enum_values) {
        if (index > 0) {
            choices += (index + 1 == key.enum_values.size()) ? " or " : ", ";
        }
        choices += std::format("\"{}\"", allowed);
        ++index;
    }
    return choices;
}

// Advisory exclusive flock on a lock file beside settings.toml (same retry budget as
// StateKeeper's FolderLock). Never unlinks the lock file so concurrent waiters share one inode.
class SettingsLock {
public:
    SettingsLock() noexcept = default;

    explicit SettingsLock(const std::filesystem::path& lock_file)
        : fd_{::open(lock_file.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600)} {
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

    ~SettingsLock() {
        if (fd_ >= 0) {
            ::close(fd_);
        }
    }

    SettingsLock(const SettingsLock&) = delete;
    SettingsLock& operator=(const SettingsLock&) = delete;

    SettingsLock(SettingsLock&& other) noexcept
        : fd_{std::exchange(other.fd_, -1)}, error_{other.error_} {}

    SettingsLock& operator=(SettingsLock&& other) noexcept {
        if (this != &other) {
            if (fd_ >= 0) {
                ::close(fd_);
            }
            fd_ = std::exchange(other.fd_, -1);
            error_ = other.error_;
        }
        return *this;
    }

    [[nodiscard]] const std::error_code& error() const noexcept { return error_; }

private:
    int fd_{-1};
    std::error_code error_;
};

bool valid_file_path(const std::filesystem::path& path) {
    if (path.empty() || !path.has_filename()) {
        return false;
    }
    const std::filesystem::path name = path.filename();
    return name != "." && name != "..";
}

// Locks the fixed lock file beside path (independent of whether path currently exists) so
// set/unset/reset serialize across creation, removal and symlink checks. When path's directory is
// read-only and path is a symlink into a writable directory, falls back to locking beside the
// symlink target.
std::expected<SettingsLock, std::string> acquire_settings_lock(const std::filesystem::path& path,
                                                               bool create_dir, bool& dir_missing) {
    dir_missing = false;
    const std::filesystem::path dir = path.parent_path();
    const std::filesystem::path base_dir = dir.empty() ? std::filesystem::path{"."} : dir;
    if (create_dir) {
        if (!dir.empty()) {
            if (const std::error_code error = make_private_folders(dir)) {
                return std::unexpected(
                    std::format("cannot create {}: {}", dir.string(), error.message()));
            }
        }
    } else {
        struct stat dir_info{};
        if (::stat(base_dir.c_str(), &dir_info) != 0) {
            if (errno == ENOENT || errno == ENOTDIR) {
                dir_missing = true;
                return SettingsLock{};
            }
            const std::error_code error{errno, std::generic_category()};
            return std::unexpected(
                std::format("cannot access {}: {}", base_dir.string(), error.message()));
        }
    }

    const std::filesystem::path primary_lock =
        base_dir / ("." + path.filename().string() + ".lock");
    SettingsLock lock{primary_lock};
    if (!lock.error()) {
        return lock;
    }

    // Fallback when path's folder is read-only (e.g. Home Manager) and path is a symlink into a
    // writable folder: lock beside the resolved target instead.
    if (lock.error() == std::errc::permission_denied ||
        lock.error() == std::errc::read_only_file_system) {
        struct stat info{};
        if (::lstat(path.c_str(), &info) == 0 && S_ISLNK(info.st_mode)) {
            std::error_code canon_err;
            const std::filesystem::path target = std::filesystem::canonical(path, canon_err);
            if (canon_err) {
                return std::unexpected(
                    std::format("cannot access {}: {}", path.string(), canon_err.message()));
            }
            const std::filesystem::path target_dir =
                target.parent_path().empty() ? std::filesystem::path{"."} : target.parent_path();
            const std::filesystem::path target_lock =
                target_dir / ("." + target.filename().string() + ".lock");
            SettingsLock fallback{target_lock};
            if (!fallback.error()) {
                return fallback;
            }
            return std::unexpected(
                std::format("cannot lock {}: {}", path.string(), fallback.error().message()));
        }
    }

    return std::unexpected(
        std::format("cannot lock {}: {}", path.string(), lock.error().message()));
}

std::expected<void, std::string> write_overlay_file(const std::filesystem::path& path,
                                                    const SettingsOverlay& overlay) {
    const std::expected<std::string, std::string> text = format_settings_overlay(overlay);
    if (!text) {
        return std::unexpected(text.error());
    }
    const WriteOptions options{.mode = 0600, .private_file = false, .through_links = true};
    if (const std::error_code error = write_file_atomically(path, *text, options)) {
        return std::unexpected(std::format("cannot write {}: {}", path.string(), error.message()));
    }
    return {};
}

// Loads existing settings.toml before a mutation. Fails when the file exists but cannot be read,
// has a syntax error, or contains unknown keys / invalid values, so nothing is silently dropped.
std::expected<SettingsOverlay, std::string> read_overlay_for_update(
    const std::filesystem::path& path, bool& existed) {
    existed = false;
    const TextFile file = read_text_file(path, kMaxSettingsOverlayBytes);
    if (file.status == TextFileStatus::missing) {
        return SettingsOverlay{};
    }
    existed = true;
    if (file.status != TextFileStatus::ok) {
        return std::unexpected(std::format("cannot read {}: {}", path.string(), file.error));
    }
    SettingsOverlayResult parsed = parse_settings_overlay(file.text, path.string());
    if (!parsed.from_file || !parsed.problems.empty()) {
        const std::string detail =
            parsed.problems.empty() ? "syntax error" : parsed.problems.front();
        return std::unexpected(std::format(
            "cannot update {} while it has problems (fix or reset it): {}", path.string(), detail));
    }
    return std::move(parsed.overlay);
}

}  // namespace

SettingValue SettingValue::from_bool(bool value) noexcept {
    SettingValue out;
    out.type = ConfigKeyType::boolean;
    out.bool_value = value;
    return out;
}

SettingValue SettingValue::from_int(std::int64_t value) noexcept {
    SettingValue out;
    out.type = ConfigKeyType::integer;
    out.int_value = value;
    return out;
}

SettingValue SettingValue::from_float(double value) noexcept {
    SettingValue out;
    out.type = ConfigKeyType::floating;
    out.float_value = value == 0.0 ? 0.0 : value;
    return out;
}

SettingValue SettingValue::from_enum(std::string value) {
    SettingValue out;
    out.type = ConfigKeyType::enumeration;
    out.string_value = std::move(value);
    return out;
}

SettingValue SettingValue::from_string(std::string value) {
    SettingValue out;
    out.type = ConfigKeyType::string;
    out.string_value = std::move(value);
    return out;
}

SettingValue SettingValue::from_color(std::uint32_t rgb) noexcept {
    SettingValue out;
    out.type = ConfigKeyType::color;
    out.color_value = rgb;
    return out;
}

bool SettingValue::operator==(const SettingValue& other) const noexcept {
    if (type != other.type) {
        return false;
    }
    switch (type) {
        case ConfigKeyType::boolean:
            return bool_value == other.bool_value;
        case ConfigKeyType::integer:
            return int_value == other.int_value;
        case ConfigKeyType::floating:
            return float_value == other.float_value;
        case ConfigKeyType::enumeration:
        case ConfigKeyType::string:
            return string_value == other.string_value;
        case ConfigKeyType::color:
            return color_value == other.color_value;
        case ConfigKeyType::string_array:
        case ConfigKeyType::table_array:
            return true;
    }
    return false;
}

const SettingValue* SettingsOverlay::find(ConfigKeyId id) const noexcept {
    const auto it = values_.find(id);
    return it == values_.end() ? nullptr : &it->second;
}

std::expected<void, std::string> SettingsOverlay::set(ConfigKeyId id, SettingValue value) {
    if (const std::expected<void, std::string> valid = validate_setting(id, value); !valid) {
        return valid;
    }
    values_.insert_or_assign(id, std::move(value));
    return {};
}

std::expected<void, std::string> validate_setting(ConfigKeyId id, const SettingValue& value) {
    if (static_cast<std::size_t>(id) >= kConfigKeyCount) {
        return std::unexpected(std::string{"unknown config key"});
    }
    const ConfigKey& key = config_key(id);
    const std::string label = key_label(key);
    if (!key.scalar) {
        return std::unexpected(std::format("'{}' is only allowed in config.toml", label));
    }
    if (value.type != key.type) {
        return std::unexpected(std::format("'{}' received a value of the wrong type", label));
    }
    switch (key.type) {
        case ConfigKeyType::boolean:
            return {};
        case ConfigKeyType::integer:
            if (!key.accepts_int(value.int_value)) {
                return std::unexpected(std::format("'{}' must be between {} and {}, got {}", label,
                                                   key.int_min, key.int_max, value.int_value));
            }
            return {};
        case ConfigKeyType::floating:
            if (!std::isfinite(value.float_value) || !key.accepts_float(value.float_value)) {
                return std::unexpected(std::format("'{}' must be between {:g} and {:g}", label,
                                                   key.float_min, key.float_max));
            }
            return {};
        case ConfigKeyType::enumeration:
            if (key.enum_index(value.string_value) == std::string_view::npos) {
                return std::unexpected(
                    std::format("'{}' must be {}", label, format_enum_choices(key)));
            }
            return {};
        case ConfigKeyType::string:
            if (!key.accepts_string(value.string_value)) {
                return std::unexpected(std::format("'{}' must not be empty", label));
            }
            if (!valid_utf8(value.string_value)) {
                return std::unexpected(std::format("'{}' is not valid UTF-8", label));
            }
            if (has_control_char(value.string_value)) {
                return std::unexpected(
                    std::format("'{}' must not contain control characters", label));
            }
            return {};
        case ConfigKeyType::color:
            if (value.color_value > 0xFFFFFFU) {
                return std::unexpected(
                    std::format("'{}' must be a 24-bit RGB colour (#rrggbb)", label));
            }
            return {};
        case ConfigKeyType::string_array:
        case ConfigKeyType::table_array:
            break;
    }
    return std::unexpected(std::format("'{}' is only allowed in config.toml", label));
}

std::expected<std::string, std::string> format_settings_overlay(const SettingsOverlay& overlay) {
    for (const auto& [id, value] : overlay.values()) {
        if (const std::expected<void, std::string> valid = validate_setting(id, value); !valid) {
            return std::unexpected(valid.error());
        }
    }

    std::string out{kOverlayHeader};
    std::string_view current_section;
    for (const ConfigKey& key : kConfigKeys) {
        const SettingValue* value = overlay.find(key.id);
        if (value == nullptr) {
            continue;
        }
        if (key.section != current_section) {
            out += std::format("\n[{}]\n", key.section);
            current_section = key.section;
        }
        out += key.name;
        out += " = ";
        switch (key.type) {
            case ConfigKeyType::boolean:
                out += value->bool_value ? "true" : "false";
                break;
            case ConfigKeyType::integer:
                out += std::format("{}", value->int_value);
                break;
            case ConfigKeyType::floating:
                out += format_toml_float(value->float_value);
                break;
            case ConfigKeyType::enumeration:
            case ConfigKeyType::string:
                out += toml_basic_string(value->string_value);
                break;
            case ConfigKeyType::color:
                out += std::format("\"#{:06x}\"", value->color_value);
                break;
            case ConfigKeyType::string_array:
            case ConfigKeyType::table_array:
                return std::unexpected(
                    std::format("'{}' is only allowed in config.toml", key_label(key)));
        }
        out.push_back('\n');
    }
    return out;
}

SettingsOverlayResult parse_settings_overlay(std::string_view text, std::string_view source) {
    struct Problem {
        toml::source_position where;
        std::string text;
    };

    SettingsOverlayResult result;
    std::vector<Problem> problems;
    const auto report = [&](const toml::source_region& where, std::string_view what) {
        std::string line =
            std::format("{}:{}:{}: {}", source, where.begin.line, where.begin.column, what);
        problems.push_back({.where = where.begin, .text = std::move(line)});
    };
    const auto store = [&](const toml::source_region& where, ConfigKeyId id, SettingValue val) {
        if (const std::expected<void, std::string> ok = result.overlay.set(id, std::move(val));
            !ok) {
            report(where, ok.error());
        }
    };

    toml::table root;
    try {
        root = toml::parse(text, source);
        result.from_file = true;
    } catch (const toml::parse_error& e) {
        report(e.source(), std::format("{}; the whole file is ignored, config.toml values kept",
                                       e.description()));
        result.problems.push_back(std::move(problems.front().text));
        return result;
    }

    for (const auto& [sec_key, sec_node] : root) {
        const std::string_view section = sec_key.str();
        if (const ConfigKey* top = find_config_key(section, ""); top != nullptr && !top->scalar) {
            report(sec_key.source(),
                   std::format("'{}' is only allowed in config.toml; ignored", section));
            continue;
        }
        if (!has_config_section(section)) {
            report(sec_key.source(), std::format("unknown section or key '{}'; ignored", section));
            continue;
        }
        const toml::table* table = sec_node.as_table();
        if (table == nullptr) {
            report(sec_node.source(), std::format("'{}' must be a section ([{}]), got {}; ignored",
                                                  section, section, node_type_name(sec_node)));
            continue;
        }
        for (const auto& [key, value] : *table) {
            const std::string path = std::format("{}.{}", section, key.str());
            const ConfigKey* meta = find_config_key(section, key.str());
            if (meta == nullptr) {
                report(key.source(), std::format("unknown key '{}'; ignored", path));
                continue;
            }
            if (!meta->scalar) {
                report(key.source(),
                       std::format("'{}' is only allowed in config.toml; ignored", path));
                continue;
            }
            switch (meta->type) {
                case ConfigKeyType::boolean: {
                    const auto* v = value.as_boolean();
                    if (v == nullptr) {
                        report(value.source(),
                               std::format("'{}' must be true or false, got {}; ignored", path,
                                           node_type_name(value)));
                        continue;
                    }
                    store(value.source(), meta->id, SettingValue::from_bool(v->get()));
                    break;
                }
                case ConfigKeyType::integer: {
                    const auto* v = value.as_integer();
                    if (v == nullptr) {
                        report(value.source(),
                               std::format("'{}' must be an integer, got {}; ignored", path,
                                           node_type_name(value)));
                        continue;
                    }
                    if (!meta->accepts_int(v->get())) {
                        report(value.source(),
                               std::format("'{}' must be between {} and {}, got {}; ignored", path,
                                           meta->int_min, meta->int_max, v->get()));
                        continue;
                    }
                    store(value.source(), meta->id, SettingValue::from_int(v->get()));
                    break;
                }
                case ConfigKeyType::floating: {
                    const auto v = value.value<double>();
                    if (!v || !std::isfinite(*v)) {
                        report(value.source(), std::format("'{}' must be a number, got {}; ignored",
                                                           path, node_type_name(value)));
                        continue;
                    }
                    if (!meta->accepts_float(*v)) {
                        report(value.source(),
                               std::format("'{}' must be between {:g} and {:g}, got {:g}; ignored",
                                           path, meta->float_min, meta->float_max, *v));
                        continue;
                    }
                    store(value.source(), meta->id, SettingValue::from_float(*v));
                    break;
                }
                case ConfigKeyType::enumeration: {
                    const auto* v = value.as_string();
                    if (v == nullptr) {
                        report(value.source(), std::format("'{}' must be a string, got {}; ignored",
                                                           path, node_type_name(value)));
                        continue;
                    }
                    if (meta->enum_index(v->get()) == std::string_view::npos) {
                        report(value.source(), std::format("'{}' must be {}; ignored", path,
                                                           format_enum_choices(*meta)));
                        continue;
                    }
                    store(value.source(), meta->id, SettingValue::from_enum(v->get()));
                    break;
                }
                case ConfigKeyType::string: {
                    const auto* v = value.as_string();
                    if (v == nullptr) {
                        report(value.source(), std::format("'{}' must be a string, got {}; ignored",
                                                           path, node_type_name(value)));
                        continue;
                    }
                    if (!meta->accepts_string(v->get())) {
                        report(value.source(),
                               std::format("'{}' must not be empty; ignored", path));
                        continue;
                    }
                    if (!valid_utf8(v->get()) || has_control_char(v->get())) {
                        report(
                            value.source(),
                            std::format("'{}' must not contain control characters; ignored", path));
                        continue;
                    }
                    store(value.source(), meta->id, SettingValue::from_string(v->get()));
                    break;
                }
                case ConfigKeyType::color: {
                    const auto* v = value.as_string();
                    if (v == nullptr) {
                        report(value.source(),
                               std::format("'{}' must be a colour \"#rrggbb\", got {}; ignored",
                                           path, node_type_name(value)));
                        continue;
                    }
                    std::uint32_t rgb = 0;
                    if (!meta->parse_color(v->get(), rgb)) {
                        report(value.source(),
                               std::format(R"('{}': "{}" is not a colour "#rrggbb"; ignored)", path,
                                           v->get()));
                        continue;
                    }
                    store(value.source(), meta->id, SettingValue::from_color(rgb));
                    break;
                }
                case ConfigKeyType::string_array:
                case ConfigKeyType::table_array:
                    break;
            }
        }
    }

    std::ranges::stable_sort(problems, [](const Problem& a, const Problem& b) {
        return std::pair{a.where.line, a.where.column} < std::pair{b.where.line, b.where.column};
    });
    result.problems.reserve(problems.size());
    for (Problem& problem : problems) {
        result.problems.push_back(std::move(problem.text));
    }
    return result;
}

SettingsOverlayResult load_settings_overlay(const std::filesystem::path& path) {
    const TextFile file = read_text_file(path, kMaxSettingsOverlayBytes);
    if (file.status == TextFileStatus::missing) {
        return {};
    }
    if (file.status != TextFileStatus::ok) {
        SettingsOverlayResult result;
        result.problems.push_back(
            std::format("{}: {}; config.toml values kept", path.string(), file.error));
        return result;
    }
    return parse_settings_overlay(file.text, path.string());
}

void apply_settings_overlay(const SettingsOverlay& overlay, Config& config) {
    for (const auto& [id, value] : overlay.values()) {
        switch (id) {
            case ConfigKeyId::font_family:
                config.font.family = value.string_value;
                break;
            case ConfigKeyId::font_monospace:
                config.font.monospace = value.string_value;
                break;
            case ConfigKeyId::font_size:
                config.font.size = static_cast<float>(value.float_value);
                break;
            case ConfigKeyId::pointer_double_click_ms:
                config.pointer.double_click_ms = static_cast<int>(value.int_value);
                break;
            case ConfigKeyId::pointer_double_click_distance:
                config.pointer.double_click_distance = static_cast<int>(value.int_value);
                break;
            case ConfigKeyId::window_title_bar:
                config.window.title_bar =
                    config_key(ConfigKeyId::window_title_bar).enum_index(value.string_value) == 1
                        ? Config::Window::TitleBar::compositor
                        : Config::Window::TitleBar::integrated;
                break;
            case ConfigKeyId::window_background_opacity:
                config.window.background_opacity = static_cast<float>(value.float_value);
                break;
            case ConfigKeyId::window_corner_radius:
                config.window.corner_radius = static_cast<int>(value.int_value);
                break;
            case ConfigKeyId::window_activate_existing:
                config.window.activate_existing = value.bool_value;
                break;
            case ConfigKeyId::icon_follow_accent:
                config.icon.follow_accent = value.bool_value;
                break;
            case ConfigKeyId::terminal_program:
                config.terminal.program = value.string_value;
                break;
            case ConfigKeyId::open_programs:
                config.open.programs = value.bool_value;
                break;
            case ConfigKeyId::view_per_folder:
                config.view.per_folder = value.bool_value;
                break;
            case ConfigKeyId::view_scrollbar_always_visible:
                config.view.scrollbar_always_visible = value.bool_value;
                break;
            case ConfigKeyId::view_alternate_rows:
                config.view.alternate_rows = value.bool_value;
                break;
            case ConfigKeyId::view_split_view:
                config.view.split_view = value.bool_value;
                break;
            case ConfigKeyId::view_open_on_drag:
                config.view.open_on_drag = value.bool_value;
                break;
            case ConfigKeyId::syntax_keyword:
                config.syntax.colours.at(0) = value.color_value;
                break;
            case ConfigKeyId::syntax_type:
                config.syntax.colours.at(1) = value.color_value;
                break;
            case ConfigKeyId::syntax_string:
                config.syntax.colours.at(2) = value.color_value;
                break;
            case ConfigKeyId::syntax_number:
                config.syntax.colours.at(3) = value.color_value;
                break;
            case ConfigKeyId::syntax_comment:
                config.syntax.colours.at(4) = value.color_value;
                break;
            case ConfigKeyId::syntax_function:
                config.syntax.colours.at(5) = value.color_value;
                break;
            case ConfigKeyId::syntax_added:
                config.syntax.colours.at(6) = value.color_value;
                break;
            case ConfigKeyId::syntax_removed:
                config.syntax.colours.at(7) = value.color_value;
                break;
            case ConfigKeyId::syntax_background:
                config.syntax.background = value.color_value;
                break;
            case ConfigKeyId::sidebar_tree:
                config.sidebar.tree = value.bool_value;
                break;
            case ConfigKeyId::thumbnails_skip_removable:
                config.thumbnails.skip_removable = value.bool_value;
                break;
            case ConfigKeyId::network_disconnect_on_quit:
                config.network.disconnect_on_quit = value.bool_value;
                break;
            case ConfigKeyId::notifications_long_operations:
                config.notifications.long_operations = value.bool_value;
                break;
            case ConfigKeyId::render_software:
                config.render.software = value.bool_value;
                break;
            case ConfigKeyId::terminal_args:
            case ConfigKeyId::sidebar_places_order:
            case ConfigKeyId::sidebar_places_hidden:
            case ConfigKeyId::sidebar_drives_order:
            case ConfigKeyId::sidebar_drives_hidden:
            case ConfigKeyId::thumbnails_skip:
            case ConfigKeyId::action:
            case ConfigKeyId::count:
                break;
        }
    }
}

bool current_setting(const Config& config, ConfigKeyId id, SettingValue& value) {
    const auto colour = [&value](const std::optional<std::uint32_t>& rgb) {
        if (!rgb) {
            return false;
        }
        value = SettingValue::from_color(*rgb);
        return true;
    };
    switch (id) {
        case ConfigKeyId::font_family:
            value = SettingValue::from_string(config.font.family);
            return true;
        case ConfigKeyId::font_monospace:
            value = SettingValue::from_string(config.font.monospace);
            return true;
        case ConfigKeyId::font_size:
            value = SettingValue::from_float(static_cast<double>(config.font.size));
            return true;
        case ConfigKeyId::pointer_double_click_ms:
            value = SettingValue::from_int(config.pointer.double_click_ms);
            return true;
        case ConfigKeyId::pointer_double_click_distance:
            value = SettingValue::from_int(config.pointer.double_click_distance);
            return true;
        case ConfigKeyId::window_title_bar:
            value = SettingValue::from_enum(std::string{kTitleBarValues.at(
                config.window.title_bar == Config::Window::TitleBar::compositor ? 1 : 0)});
            return true;
        case ConfigKeyId::window_background_opacity:
            value = SettingValue::from_float(static_cast<double>(config.window.background_opacity));
            return true;
        case ConfigKeyId::window_corner_radius:
            value = SettingValue::from_int(config.window.corner_radius);
            return true;
        case ConfigKeyId::window_activate_existing:
            value = SettingValue::from_bool(config.window.activate_existing);
            return true;
        case ConfigKeyId::icon_follow_accent:
            value = SettingValue::from_bool(config.icon.follow_accent);
            return true;
        case ConfigKeyId::terminal_program:
            if (config.terminal.program.empty()) {
                return false;
            }
            value = SettingValue::from_string(config.terminal.program);
            return true;
        case ConfigKeyId::open_programs:
            value = SettingValue::from_bool(config.open.programs);
            return true;
        case ConfigKeyId::view_per_folder:
            value = SettingValue::from_bool(config.view.per_folder);
            return true;
        case ConfigKeyId::view_scrollbar_always_visible:
            value = SettingValue::from_bool(config.view.scrollbar_always_visible);
            return true;
        case ConfigKeyId::view_alternate_rows:
            value = SettingValue::from_bool(config.view.alternate_rows);
            return true;
        case ConfigKeyId::view_split_view:
            value = SettingValue::from_bool(config.view.split_view);
            return true;
        case ConfigKeyId::view_open_on_drag:
            value = SettingValue::from_bool(config.view.open_on_drag);
            return true;
        case ConfigKeyId::syntax_keyword:
            return colour(config.syntax.colours.at(0));
        case ConfigKeyId::syntax_type:
            return colour(config.syntax.colours.at(1));
        case ConfigKeyId::syntax_string:
            return colour(config.syntax.colours.at(2));
        case ConfigKeyId::syntax_number:
            return colour(config.syntax.colours.at(3));
        case ConfigKeyId::syntax_comment:
            return colour(config.syntax.colours.at(4));
        case ConfigKeyId::syntax_function:
            return colour(config.syntax.colours.at(5));
        case ConfigKeyId::syntax_added:
            return colour(config.syntax.colours.at(6));
        case ConfigKeyId::syntax_removed:
            return colour(config.syntax.colours.at(7));
        case ConfigKeyId::syntax_background:
            return colour(config.syntax.background);
        case ConfigKeyId::sidebar_tree:
            value = SettingValue::from_bool(config.sidebar.tree);
            return true;
        case ConfigKeyId::thumbnails_skip_removable:
            value = SettingValue::from_bool(config.thumbnails.skip_removable);
            return true;
        case ConfigKeyId::network_disconnect_on_quit:
            value = SettingValue::from_bool(config.network.disconnect_on_quit);
            return true;
        case ConfigKeyId::notifications_long_operations:
            value = SettingValue::from_bool(config.notifications.long_operations);
            return true;
        case ConfigKeyId::render_software:
            value = SettingValue::from_bool(config.render.software);
            return true;
        case ConfigKeyId::terminal_args:
        case ConfigKeyId::sidebar_places_order:
        case ConfigKeyId::sidebar_places_hidden:
        case ConfigKeyId::sidebar_drives_order:
        case ConfigKeyId::sidebar_drives_hidden:
        case ConfigKeyId::thumbnails_skip:
        case ConfigKeyId::action:
        case ConfigKeyId::count:
            break;
    }
    return false;
}

SettingsSnapshot load_settings_snapshot(const std::filesystem::path& config_path) {
    SettingsSnapshot snapshot;
    if (const TextFile file = read_text_file(config_path); file.status == TextFileStatus::ok) {
        ConfigResult parsed = parse_config(file.text, config_path.string());
        if (parsed.from_file) {
            snapshot.base = std::move(parsed.config);
        } else {
            snapshot.problem = parsed.problems.empty()
                                   ? std::format("{}: does not parse", config_path.string())
                                   : std::move(parsed.problems.front());
            snapshot.problem_in_config = true;
        }
    } else if (file.status != TextFileStatus::missing) {
        snapshot.problem = std::format("{}: {}", config_path.string(), file.error);
        snapshot.problem_in_config = true;
    }
    SettingsOverlayResult overlay = load_settings_overlay(settings_overlay_path(config_path));
    snapshot.overlay = std::move(overlay.overlay);
    if (snapshot.problem.empty() && !overlay.problems.empty()) {
        snapshot.problem = std::move(overlay.problems.front());
    }
    return snapshot;
}

bool settings_overlay_is_config(const std::filesystem::path& config_path) {
    const std::filesystem::path overlay = settings_overlay_path(config_path);
    if (overlay.empty() || overlay == config_path) {
        return true;
    }
    std::error_code error;
    return std::filesystem::equivalent(overlay, config_path, error);
}

std::expected<void, std::string> set_setting(const std::filesystem::path& path, ConfigKeyId id,
                                             SettingValue value) {
    if (const std::expected<void, std::string> valid = validate_setting(id, value); !valid) {
        return valid;
    }
    if (!valid_file_path(path)) {
        return std::unexpected(std::string{"no settings file path"});
    }
    bool dir_missing = false;
    const std::expected<SettingsLock, std::string> lock =
        acquire_settings_lock(path, /*create_dir=*/true, dir_missing);
    if (!lock) {
        return std::unexpected(lock.error());
    }
    bool existed = false;
    std::expected<SettingsOverlay, std::string> current = read_overlay_for_update(path, existed);
    if (!current) {
        return std::unexpected(current.error());
    }
    if (const std::expected<void, std::string> set_ok = current->set(id, std::move(value));
        !set_ok) {
        return set_ok;
    }
    return write_overlay_file(path, *current);
}

std::expected<void, std::string> unset_setting(const std::filesystem::path& path, ConfigKeyId id) {
    if (static_cast<std::size_t>(id) >= kConfigKeyCount) {
        return std::unexpected(std::string{"unknown config key"});
    }
    const ConfigKey& key = config_key(id);
    if (!key.scalar) {
        return std::unexpected(std::format("'{}' is only allowed in config.toml", key_label(key)));
    }
    if (!valid_file_path(path)) {
        return std::unexpected(std::string{"no settings file path"});
    }
    bool dir_missing = false;
    const std::expected<SettingsLock, std::string> lock =
        acquire_settings_lock(path, /*create_dir=*/false, dir_missing);
    if (!lock) {
        return std::unexpected(lock.error());
    }
    if (dir_missing) {
        return {};
    }
    struct stat info{};
    if (::lstat(path.c_str(), &info) != 0) {
        if (errno == ENOENT || errno == ENOTDIR) {
            return {};
        }
        const std::error_code error{errno, std::generic_category()};
        return std::unexpected(std::format("cannot access {}: {}", path.string(), error.message()));
    }
    const bool is_link = S_ISLNK(info.st_mode);
    if (is_link) {
        std::error_code canon_err;
        static_cast<void>(std::filesystem::canonical(path, canon_err));
        if (canon_err) {
            return std::unexpected(
                std::format("cannot access {}: {}", path.string(), canon_err.message()));
        }
    }
    bool existed = false;
    std::expected<SettingsOverlay, std::string> current = read_overlay_for_update(path, existed);
    if (!current) {
        return std::unexpected(current.error());
    }
    if (!existed) {
        return {};
    }
    current->unset(id);
    if (current->empty()) {
        if (is_link) {
            return write_overlay_file(path, *current);
        }
        if (const std::error_code error = remove_file_atomically(path)) {
            return std::unexpected(
                std::format("cannot remove {}: {}", path.string(), error.message()));
        }
        return {};
    }
    return write_overlay_file(path, *current);
}

std::expected<void, std::string> reset_settings(const std::filesystem::path& path) {
    if (!valid_file_path(path)) {
        return std::unexpected(std::string{"no settings file path"});
    }
    bool dir_missing = false;
    const std::expected<SettingsLock, std::string> lock =
        acquire_settings_lock(path, /*create_dir=*/false, dir_missing);
    if (!lock) {
        return std::unexpected(lock.error());
    }
    if (dir_missing) {
        return {};
    }
    struct stat info{};
    if (::lstat(path.c_str(), &info) != 0) {
        if (errno == ENOENT || errno == ENOTDIR) {
            return {};
        }
        const std::error_code error{errno, std::generic_category()};
        return std::unexpected(std::format("cannot access {}: {}", path.string(), error.message()));
    }
    if (S_ISLNK(info.st_mode)) {
        std::error_code canon_err;
        static_cast<void>(std::filesystem::canonical(path, canon_err));
        if (canon_err) {
            return std::unexpected(
                std::format("cannot access {}: {}", path.string(), canon_err.message()));
        }
        return write_overlay_file(path, SettingsOverlay{});
    }
    if (const std::error_code error = remove_file_atomically(path)) {
        return std::unexpected(std::format("cannot remove {}: {}", path.string(), error.message()));
    }
    return {};
}

}  // namespace nordend::core
