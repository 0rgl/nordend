#include "nordend/core/config_keys.hpp"

#include <algorithm>
#include <cstddef>
#include <span>
#include <string_view>
#include <type_traits>

#include "nordend/core/config.hpp"

namespace nordend::core {
namespace {

static_assert(std::is_trivially_copyable_v<ConfigKey>);
static_assert(kConfigKeys.size() == kConfigKeyCount);

constexpr bool validate_config_keys() {
    for (std::size_t i = 0; i < kConfigKeys.size(); ++i) {
        const ConfigKey& key = kConfigKeys.at(i);
        if (static_cast<std::size_t>(key.id) != i) {
            return false;
        }
        if (key.section.empty() || key.description.empty()) {
            return false;
        }
        if (key.name.empty() != (key.type == ConfigKeyType::table_array)) {
            return false;
        }
        const bool expected_scalar =
            key.type != ConfigKeyType::string_array && key.type != ConfigKeyType::table_array;
        if (key.scalar != expected_scalar) {
            return false;
        }
        if (key.type == ConfigKeyType::color) {
            if (!key.optional || !key.default_string.empty()) {
                return false;
            }
        } else if (key.type == ConfigKeyType::string) {
            if (key.optional != key.default_string.empty()) {
                return false;
            }
            if (!key.optional && !key.accepts_string(key.default_string)) {
                return false;
            }
        } else if (key.optional) {
            return false;
        }
        if (key.type == ConfigKeyType::integer) {
            if (key.int_min > key.int_max || !key.accepts_int(key.default_int) ||
                key.int_step <= 0 || key.int_step > key.int_max - key.int_min) {
                return false;
            }
        } else if (key.int_step != 0) {
            return false;
        }
        if (key.type == ConfigKeyType::floating) {
            if (key.float_min > key.float_max ||
                !key.accepts_float(static_cast<double>(key.default_float)) ||
                key.float_step <= 0.0 || key.float_step > key.float_max - key.float_min) {
                return false;
            }
        } else if (key.float_step != 0.0) {
            return false;
        }
        if (key.type == ConfigKeyType::enumeration) {
            if (key.enum_values.empty() ||
                key.enum_index(key.default_string) == std::string_view::npos) {
                return false;
            }
        } else if (!key.enum_values.empty()) {
            return false;
        }
        // Entries sharing a section must form one contiguous block.
        if (i > 0 && kConfigKeys.at(i - 1).section != key.section) {
            for (std::size_t j = 0; j + 1 < i; ++j) {
                if (kConfigKeys.at(j).section == key.section) {
                    return false;
                }
            }
        }
        for (std::size_t j = 0; j < i; ++j) {
            const ConfigKey& prev = kConfigKeys.at(j);
            if (prev.section == key.section && prev.name == key.name) {
                return false;
            }
        }
    }
    static constexpr std::array<ConfigKeyId, Config::Syntax::kKeys.size()> kSyntaxIds{
        ConfigKeyId::syntax_keyword, ConfigKeyId::syntax_type,    ConfigKeyId::syntax_string,
        ConfigKeyId::syntax_number,  ConfigKeyId::syntax_comment, ConfigKeyId::syntax_function,
        ConfigKeyId::syntax_added,   ConfigKeyId::syntax_removed,
    };
    for (std::size_t i = 0; i < kSyntaxIds.size(); ++i) {
        if (config_key(kSyntaxIds.at(i)).name != Config::Syntax::kKeys.at(i)) {
            return false;
        }
    }
    return true;
}

static_assert(validate_config_keys());

}  // namespace

std::span<const ConfigKey> config_keys() noexcept { return kConfigKeys; }

const ConfigKey* find_config_key(std::string_view section, std::string_view name) noexcept {
    for (const ConfigKey& key : kConfigKeys) {
        if (key.section == section && key.name == name) {
            return &key;
        }
    }
    return nullptr;
}

bool has_config_section(std::string_view section) noexcept {
    return std::ranges::any_of(kConfigKeys,
                               [section](const ConfigKey& key) { return key.section == section; });
}

}  // namespace nordend::core
