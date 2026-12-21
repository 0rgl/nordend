#include "nordend/platform/applications.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <system_error>
#include <unordered_set>
#include <utility>

#include "nordend/core/file.hpp"
#include "nordend/core/i18n.hpp"
#include "nordend/platform/exec.hpp"

namespace nordend::platform {
namespace {

bool valid_utf8(std::string_view text) {
    std::size_t i = 0;
    while (i < text.size()) {
        const auto lead = static_cast<unsigned char>(text[i]);
        std::size_t length = 1;
        std::uint32_t point = lead;
        if (lead >= 0xF0U && lead <= 0xF4U) {
            length = 4;
            point = lead & 0x07U;
        } else if (lead >= 0xE0U && lead <= 0xEFU) {
            length = 3;
            point = lead & 0x0FU;
        } else if (lead >= 0xC2U && lead <= 0xDFU) {
            length = 2;
            point = lead & 0x1FU;
        } else if (lead >= 0x80U) {
            return false;
        }
        if (i + length > text.size()) {
            return false;
        }
        for (std::size_t k = 1; k < length; ++k) {
            const auto next = static_cast<unsigned char>(text[i + k]);
            if ((next & 0xC0U) != 0x80U) {
                return false;
            }
            point = (point << 6U) | (next & 0x3FU);
        }
        constexpr std::array<std::uint32_t, 5> least{0, 0, 0x80U, 0x800U, 0x10000U};
        if (point < least.at(length) || point > 0x10FFFFU ||
            (point >= 0xD800U && point <= 0xDFFFU)) {
            return false;
        }
        i += length;
    }
    return true;
}

bool valid_desktop_id(std::string_view id) {
    if (id.empty() || id.front() == ' ' || id.back() == ' ') {
        return false;
    }
    for (const char ch : id) {
        const auto byte = static_cast<unsigned char>(ch);
        if (byte < 0x20U || byte == 0x7FU || ch == ';' || ch == '=' || ch == '[' || ch == ']' ||
            ch == '\\' || ch == '/') {
            return false;
        }
    }
    return valid_utf8(id);
}

bool valid_mime_type(std::string_view mime) {
    const std::size_t slash = mime.find('/');
    if (mime.empty() || slash == std::string_view::npos || slash == 0 || slash + 1 >= mime.size() ||
        mime.find('/', slash + 1) != std::string_view::npos) {
        return false;
    }
    for (const char ch : mime) {
        const auto byte = static_cast<unsigned char>(ch);
        if (byte <= 0x20U || byte == 0x7FU || ch == ';' || ch == '=' || ch == '[' || ch == ']' ||
            ch == '\\' || ch == '#') {
            return false;
        }
    }
    return valid_utf8(mime);
}

std::string escape_list_item(std::string_view item) {
    std::string out;
    out.reserve(item.size());
    for (const char ch : item) {
        switch (ch) {
            case '\\':
                out.append("\\\\");
                break;
            case ';':
                out.append("\\;");
                break;
            case '\n':
                out.append("\\n");
                break;
            case '\r':
                out.append("\\r");
                break;
            case '\t':
                out.append("\\t");
                break;
            default:
                out.push_back(ch);
                break;
        }
    }
    return out;
}

std::string_view canonical_mime(std::string_view mime, const fs::MimeDatabase* database) {
    if (database != nullptr) {
        if (const fs::MimeId id = database->find(mime); id != fs::kUnknownMime) {
            return database->name(id);
        }
    }
    return mime;
}

std::string_view trim(std::string_view text) {
    const auto space = [](char c) { return c == ' ' || c == '\t' || c == '\r'; };
    while (!text.empty() && space(text.front())) {
        text.remove_prefix(1);
    }
    while (!text.empty() && space(text.back())) {
        text.remove_suffix(1);
    }
    return text;
}

void add_unique(std::vector<std::string>& list, const std::string& item) {
    if (std::ranges::find(list, item) == list.end()) {
        list.push_back(item);
    }
}

bool contains(const std::vector<std::string>& list, const std::string& item) {
    return std::ranges::find(list, item) != list.end();
}

// The mimeapps.list files of a dir, highest priority first.
// The mimeapps.list files of a dir, highest priority first; in a data dir, also the legacy
// defaults.list and mimeinfo.cache.
void read_lists(MimeApps& lists, const std::filesystem::path& dir,
                const std::vector<std::string>& desktops, bool data,
                const fs::MimeDatabase& database) {
    for (const std::string& desktop : desktops) {
        lists.add(core::read_text_file(dir / (desktop + "-mimeapps.list")).text, &database);
    }
    lists.add(core::read_text_file(dir / "mimeapps.list").text, &database);
    if (data) {
        lists.add(core::read_text_file(dir / "defaults.list").text, &database);
        lists.add(core::read_text_file(dir / "mimeinfo.cache").text, &database);
    }
}

}  // namespace

void MimeApps::add(std::string_view text, const fs::MimeDatabase* database) {
    std::vector<std::string> Lists::* group = nullptr;
    while (!text.empty()) {
        const std::size_t end = text.find('\n');
        const std::string_view line = trim(text.substr(0, end));
        text.remove_prefix(end == std::string_view::npos ? text.size() : end + 1);
        if (line.empty() || line.starts_with('#')) {
            continue;
        }
        if (line.starts_with('[')) {
            group = nullptr;
            if (line == "[Default Applications]") {
                group = &Lists::defaults;
            } else if (line == "[Added Associations]") {
                group = &Lists::added;
            } else if (line == "[Removed Associations]") {
                group = &Lists::removed;
            } else if (line == "[MIME Cache]") {
                group = &Lists::cached;
            }
            continue;
        }
        const std::size_t equals = line.find('=');
        if (group == nullptr || equals == std::string_view::npos) {
            continue;
        }
        std::string type{trim(line.substr(0, equals))};
        if (database != nullptr) {
            if (const fs::MimeId id = database->find(type); id != fs::kUnknownMime) {
                type = database->name(id);
            }
        }
        std::vector<std::string>& list = types[type].*group;
        for (const std::string& id : split_list(trim(line.substr(equals + 1)))) {
            add_unique(list, id);
        }
    }
}

Applications Applications::load(const Environment& environment, const fs::MimeDatabase& database) {
    Applications apps;
    apps.path_ = environment.path;
    for (const std::filesystem::path& config : environment.config_dirs) {
        Dir& dir = apps.dirs_.emplace_back();
        read_lists(dir.lists, config, environment.desktops, false, database);
    }
    for (const std::filesystem::path& data : environment.data_dirs) {
        Dir& dir = apps.dirs_.emplace_back();
        const std::filesystem::path folder = data / "applications";
        read_lists(dir.lists, folder, environment.desktops, true, database);

        std::error_code error;
        auto it = std::filesystem::recursive_directory_iterator{
            folder, std::filesystem::directory_options::skip_permission_denied, error};
        for (; !error && it != std::filesystem::recursive_directory_iterator{};
             it.increment(error)) {
            const std::filesystem::path& file = it->path();
            if (file.extension() != ".desktop" || !it->is_regular_file(error)) {
                continue;
            }
            // "kde/okular.desktop" is "kde-okular.desktop".
            std::string id = file.lexically_relative(folder).string();
            std::ranges::replace(id, '/', '-');
            if (dir.entries.contains(id)) {
                continue;
            }
            const core::TextFile text = core::read_text_file(file);
            std::optional<DesktopEntry> entry = parse_desktop_entry(text.text, environment.locale);
            if (!entry) {
                continue;
            }
            entry->id = id;
            entry->file = file;
            dir.entries.emplace(id, std::move(*entry));
        }
    }
    return apps;
}

bool Applications::masked(std::size_t index, const std::string& id) const {
    for (std::size_t i = 0; i < index; ++i) {
        if (dirs_[i].entries.contains(id)) {
            return true;
        }
    }
    return false;
}

const DesktopEntry* Applications::find(std::string_view id) const {
    const std::string key{id};
    for (const Dir& dir : dirs_) {
        const auto it = dir.entries.find(key);
        if (it == dir.entries.end()) {
            continue;
        }
        // The highest copy decides: a hidden or broken one hides the ones below.
        const DesktopEntry& entry = it->second;
        if (entry.hidden || entry.type != "Application" || entry.exec.empty()) {
            return nullptr;
        }
        if (!entry.try_exec.empty() && !find_program(entry.try_exec, path_)) {
            return nullptr;
        }
        const std::optional<std::vector<std::string>> argv = split_exec(entry.exec);
        if (!argv || !find_program(argv->front(), path_)) {
            return nullptr;
        }
        return &entry;
    }
    return nullptr;
}

std::vector<std::string> Applications::types_for(std::string_view mime,
                                                 const fs::MimeDatabase& database, bool parents) {
    // The type and its parents, breadth first, without repeats.
    std::vector<std::string> types;
    const fs::MimeId id = database.find(mime);
    types.emplace_back(id == fs::kUnknownMime ? mime : database.name(id));
    for (std::size_t i = 0; parents && i < types.size(); ++i) {
        for (const fs::MimeId parent : database.parents(database.find(types[i]))) {
            add_unique(types, std::string{database.name(parent)});
        }
    }
    return types;
}

void Applications::associate(const std::string& type, std::vector<std::string>& hits,
                             std::vector<std::string>& blocked) const {
    for (std::size_t i = 0; i < dirs_.size(); ++i) {
        const Dir& dir = dirs_[i];
        const auto consider = [&](const std::string& app, std::vector<std::string>& into) {
            if (!masked(i, app) && !contains(blocked, app) && !contains(hits, app)) {
                into.push_back(app);
            }
        };
        if (const auto it = dir.lists.types.find(type); it != dir.lists.types.end()) {
            for (const std::string& app : it->second.added) {
                consider(app, hits);
            }
            for (const std::string& app : it->second.removed) {
                consider(app, blocked);
            }
            for (const std::string& app : it->second.cached) {
                consider(app, hits);
            }
        }
    }
}

std::vector<const DesktopEntry*> Applications::all_for(std::string_view mime,
                                                       const fs::MimeDatabase& database,
                                                       bool parents) const {
    std::vector<std::string> hits;
    std::vector<std::string> blocked;  // kept from one type to the next, as GLib does
    for (const std::string& type : types_for(mime, database, parents)) {
        associate(type, hits, blocked);
    }
    std::vector<const DesktopEntry*> apps;
    for (const std::string& app : hits) {
        if (const DesktopEntry* entry = find(app)) {
            apps.push_back(entry);
        }
    }
    return apps;
}

const DesktopEntry* Applications::default_for(std::string_view mime,
                                              const fs::MimeDatabase& database) const {
    std::vector<std::string> blocked;  // kept from one type to the next, as GLib does
    for (const std::string& type : types_for(mime, database, true)) {
        std::vector<std::string> candidates;
        for (const Dir& dir : dirs_) {
            if (const auto it = dir.lists.types.find(type); it != dir.lists.types.end()) {
                for (const std::string& app : it->second.defaults) {
                    add_unique(candidates, app);
                }
            }
        }
        associate(type, candidates, blocked);
        for (const std::string& app : candidates) {
            if (const DesktopEntry* entry = find(app)) {
                return entry;
            }
        }
    }
    return nullptr;
}

std::size_t Applications::entry_count() const noexcept {
    std::size_t count = 0;
    for (const Dir& dir : dirs_) {
        count += dir.entries.size();
    }
    return count;
}

std::vector<std::string> Applications::known_types() const {
    std::unordered_set<std::string> seen;
    for (const Dir& dir : dirs_) {
        for (const auto& [type, lists] : dir.lists.types) {
            seen.insert(type);
        }
    }
    std::vector<std::string> types{seen.begin(), seen.end()};
    std::ranges::sort(types);
    return types;
}

std::expected<std::string, std::string> with_default(std::string_view text, std::string_view mime,
                                                     std::string_view desktop_id,
                                                     const fs::MimeDatabase* database) {
    if (text.contains('\0')) {
        return std::unexpected(std::string{core::tr("mimeapps.list contains a NUL byte")});
    }
    if (!valid_utf8(text)) {
        return std::unexpected(std::string{core::tr("mimeapps.list is not valid UTF-8")});
    }
    if (!valid_mime_type(mime)) {
        return std::unexpected(std::string{core::tr("invalid MIME type")});
    }
    if (!valid_desktop_id(desktop_id)) {
        return std::unexpected(std::string{core::tr("invalid application ID")});
    }
    const std::string_view canonical = canonical_mime(mime, database);
    if (!valid_mime_type(canonical)) {
        return std::unexpected(std::string{core::tr("invalid MIME type")});
    }

    const std::string_view eol =
        text.contains("\r\n") ? std::string_view{"\r\n"} : std::string_view{"\n"};

    bool in_defaults = false;
    bool first_section_seen = false;
    bool in_first_section = false;
    std::size_t insert_pos = 0;

    std::size_t pos = 0;
    while (pos < text.size()) {
        const std::size_t nl = text.find('\n', pos);
        const std::size_t line_end = nl == std::string_view::npos ? text.size() : nl + 1;
        std::size_t content_end = nl == std::string_view::npos ? text.size() : nl;
        if (content_end > pos && text[content_end - 1] == '\r') {
            --content_end;
        }
        const std::string_view content = text.substr(pos, content_end - pos);
        const std::string_view line_eol = text.substr(content_end, line_end - content_end);
        const std::string_view line = trim(content);

        if (line.starts_with('[')) {
            in_defaults = line == "[Default Applications]";
            if (in_defaults && !first_section_seen) {
                first_section_seen = true;
                in_first_section = true;
                insert_pos = line_end;
            } else {
                in_first_section = false;
            }
            pos = line_end;
            continue;
        }

        if (in_defaults && !line.empty() && !line.starts_with('#')) {
            if (const std::size_t equals = line.find('='); equals != std::string_view::npos) {
                if (in_first_section) {
                    insert_pos = line_end;
                }
                const std::string_view key = trim(line.substr(0, equals));
                if (canonical_mime(key, database) == canonical) {
                    // Rewrite only the first matching key: MimeApps::add appends entries top-down
                    // with add_unique, so the first entry on the first key decides the default
                    // while any later duplicate key lines stay untouched.
                    const std::vector<std::string> existing =
                        split_list(trim(line.substr(equals + 1)));
                    std::vector<std::string> merged;
                    merged.reserve(existing.size() + 1);
                    merged.emplace_back(desktop_id);
                    for (const std::string& item : existing) {
                        add_unique(merged, item);
                    }
                    std::string out;
                    out.reserve(text.size() + canonical.size() + desktop_id.size() + 4);
                    out.append(text.substr(0, pos));
                    out.append(canonical);
                    out.push_back('=');
                    for (const std::string& item : merged) {
                        out.append(escape_list_item(item));
                        out.push_back(';');
                    }
                    out.append(line_eol);
                    out.append(text.substr(line_end));
                    return out;
                }
            }
        }
        pos = line_end;
    }

    if (first_section_seen) {
        const bool needs_leading_eol = insert_pos > 0 && text[insert_pos - 1] != '\n';
        std::string out;
        out.reserve(text.size() + canonical.size() + desktop_id.size() + 8);
        out.append(text.substr(0, insert_pos));
        if (needs_leading_eol) {
            out.append(eol);
        }
        out.append(canonical);
        out.push_back('=');
        out.append(desktop_id);
        out.push_back(';');
        out.append(eol);
        out.append(text.substr(insert_pos));
        return out;
    }

    std::string out;
    out.reserve(text.size() + 32 + canonical.size() + desktop_id.size());
    out.append(text);
    if (!text.empty()) {
        std::string_view tail = text;
        const bool ended_with_nl = tail.back() == '\n';
        if (ended_with_nl) {
            tail.remove_suffix(1);
            if (!tail.empty() && tail.back() == '\r') {
                tail.remove_suffix(1);
            }
        } else {
            out.append(eol);
        }
        const std::size_t prev_nl = tail.rfind('\n');
        const std::string_view last_line =
            prev_nl == std::string_view::npos ? tail : tail.substr(prev_nl + 1);
        if (!trim(last_line).empty()) {
            out.append(eol);
        }
    }
    out.append("[Default Applications]");
    out.append(eol);
    out.append(canonical);
    out.push_back('=');
    out.append(desktop_id);
    out.push_back(';');
    out.append(eol);
    return out;
}

std::expected<void, std::string> set_default_application(const Environment& environment,
                                                         std::string_view mime,
                                                         std::string_view desktop_id,
                                                         const fs::MimeDatabase* database) {
    if (environment.config_dirs.empty() || !environment.config_dirs.front().is_absolute()) {
        return std::unexpected(std::string{core::tr("no configuration folder")});
    }
    const std::filesystem::path target = environment.config_dirs.front() / "mimeapps.list";
    const core::TextFile file = core::read_text_file(target, kMaxMimeAppsBytes);
    if (!file.error.empty()) {
        return std::unexpected(core::trf("cannot read mimeapps.list: {}", file.error));
    }
    const std::expected<std::string, std::string> updated =
        with_default(file.text, mime, desktop_id, database);
    if (!updated) {
        return std::unexpected(updated.error());
    }
    if (const std::error_code error = core::write_file_atomically(target, *updated)) {
        return std::unexpected(core::trf("cannot write mimeapps.list: {}", error.message()));
    }
    return {};
}

std::string overriding_desktop_mimeapps(const Environment& environment, std::string_view mime,
                                        const Applications& apps,
                                        const fs::MimeDatabase& database) {
    if (environment.config_dirs.empty()) {
        return {};
    }
    const std::string canonical{canonical_mime(mime, &database)};
    const std::filesystem::path& config_home = environment.config_dirs.front();
    for (const std::string& desktop : environment.desktops) {
        const std::string filename = desktop + "-mimeapps.list";
        const core::TextFile file = core::read_text_file(config_home / filename, kMaxMimeAppsBytes);
        if (!file.exists || !file.error.empty()) {
            continue;
        }
        MimeApps lists;
        lists.add(file.text, &database);
        const auto it = lists.types.find(canonical);
        if (it == lists.types.end()) {
            continue;
        }
        for (const std::string& id : it->second.defaults) {
            if (apps.find(id) != nullptr) {
                return filename;
            }
        }
    }
    return {};
}

}  // namespace nordend::platform
