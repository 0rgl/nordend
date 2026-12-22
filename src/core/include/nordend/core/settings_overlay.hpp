#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "nordend/core/config.hpp"
#include "nordend/core/config_keys.hpp"

// Read, validation, serialization and atomic update of settings.toml, the scalar overlay written
// by Nordend's settings panel beside config.toml. config.toml itself is never written by Nordend.
namespace nordend::core {

inline constexpr std::size_t kMaxSettingsOverlayBytes = std::size_t{1024} * 1024;

struct SettingValue {
    ConfigKeyType type{ConfigKeyType::boolean};
    bool bool_value{false};
    std::int64_t int_value{0};
    double float_value{0.0};
    std::uint32_t color_value{0};
    std::string string_value;  // for string and enumeration keys

    [[nodiscard]] static SettingValue from_bool(bool value) noexcept;
    [[nodiscard]] static SettingValue from_int(std::int64_t value) noexcept;
    [[nodiscard]] static SettingValue from_float(double value) noexcept;
    [[nodiscard]] static SettingValue from_enum(std::string value);
    [[nodiscard]] static SettingValue from_string(std::string value);
    [[nodiscard]] static SettingValue from_color(std::uint32_t rgb) noexcept;

    [[nodiscard]] bool operator==(const SettingValue& other) const noexcept;
};

// Scalar key overrides held in settings.toml.
class SettingsOverlay {
public:
    using Map = std::map<ConfigKeyId, SettingValue>;

    [[nodiscard]] bool empty() const noexcept { return values_.empty(); }

    [[nodiscard]] std::size_t size() const noexcept { return values_.size(); }

    [[nodiscard]] bool contains(ConfigKeyId id) const noexcept { return values_.contains(id); }

    [[nodiscard]] const SettingValue* find(ConfigKeyId id) const noexcept;

    [[nodiscard]] const Map& values() const noexcept { return values_; }

    // Validates value against the key table before storing; returns an error message on failure.
    [[nodiscard]] std::expected<void, std::string> set(ConfigKeyId id, SettingValue value);

    bool unset(ConfigKeyId id) noexcept { return values_.erase(id) > 0; }

    void clear() noexcept { values_.clear(); }

    [[nodiscard]] bool operator==(const SettingsOverlay&) const noexcept = default;

private:
    Map values_;
};

struct SettingsOverlayResult {
    SettingsOverlay overlay;
    bool from_file{false};  // parsed without a syntax error (false on missing or syntax error)
    std::vector<std::string> problems;
};

// Validates a key/value pair against kConfigKeys (scalar only, type, bounds/enum/colour,
// non-empty valid UTF-8 without control characters for strings).
[[nodiscard]] std::expected<void, std::string> validate_setting(ConfigKeyId id,
                                                                const SettingValue& value);

// Pure serializer: validates every entry and emits TOML in kConfigKeys order with a short header.
[[nodiscard]] std::expected<std::string, std::string> format_settings_overlay(
    const SettingsOverlay& overlay);

// Parses TOML text as a settings.toml overlay (scalar keys only).
[[nodiscard]] SettingsOverlayResult parse_settings_overlay(std::string_view text,
                                                           std::string_view source);

// Reads and parses a settings.toml file. A missing file is not a problem (empty overlay).
[[nodiscard]] SettingsOverlayResult load_settings_overlay(const std::filesystem::path& path);

// Applies every override in overlay onto config.
void apply_settings_overlay(const SettingsOverlay& overlay, Config& config);

// The value config holds for a scalar key; false for an optional key left unset, or a key that is
// not scalar.
[[nodiscard]] bool current_setting(const Config& config, ConfigKeyId id, SettingValue& value);

// What the settings panel shows: config.toml alone, and settings.toml over it.
struct SettingsSnapshot {
    Config base;  // config.toml, or the defaults when it is missing or does not parse
    SettingsOverlay overlay;
    // The first problem that stops the panel's changes from applying; empty when they apply.
    std::string problem;
    bool problem_in_config = false;  // config.toml's, which keeps the settings in use as they are
};

[[nodiscard]] SettingsSnapshot load_settings_snapshot(const std::filesystem::path& config_path);

// True when settings.toml would be config.toml itself (--config naming settings.toml, or a link
// between the two): the panel then has no file of its own to write or remove.
[[nodiscard]] bool settings_overlay_is_config(const std::filesystem::path& config_path);

// Re-reads settings.toml (if present), sets id = value, and writes atomically (preserving mode
// and symlinks). Fails without touching the existing file on validation, read, parse or I/O error.
[[nodiscard]] std::expected<void, std::string> set_setting(const std::filesystem::path& path,
                                                           ConfigKeyId id, SettingValue value);

// Re-reads settings.toml (if present), removes id, and writes atomically (or unlinks a regular
// file when no overrides remain).
[[nodiscard]] std::expected<void, std::string> unset_setting(const std::filesystem::path& path,
                                                             ConfigKeyId id);

// Removes all overrides by deleting settings.toml. Succeeds if the file is already absent.
[[nodiscard]] std::expected<void, std::string> reset_settings(const std::filesystem::path& path);

}  // namespace nordend::core
