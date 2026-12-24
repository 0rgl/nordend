// Fuzzes batch renaming (#20) the way the panel runs it: the first byte picks the options, then
// the pattern, the replacement, the numbering and the folder's names, split by NUL bytes. A new
// name the plan lets through must be one name_problem() takes. The pattern also goes as the one
// name F2 gives several items (plan_one_name), the first keeping its own or not, under the same
// check.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "nordend/fs/batch_rename.hpp"
#include "nordend/fs/operations.hpp"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    if (size == 0) {
        return 0;
    }
    const auto flags = data[0];
    std::string_view rest{reinterpret_cast<const char*>(data + 1), size - 1};
    std::vector<std::string> fields;
    while (!rest.empty() && fields.size() < 64) {
        const std::size_t end = rest.find('\0');
        fields.emplace_back(rest.substr(0, end));
        rest.remove_prefix(end == std::string_view::npos ? rest.size() : end + 1);
    }
    fields.resize(std::max<std::size_t>(fields.size(), 3));

    nordend::fs::RenameRules rules;
    rules.find = fields[0];
    rules.replace = fields[1];
    rules.numbering = fields[2];
    rules.regex = (flags & 1U) != 0;
    rules.ignore_case = (flags & 2U) != 0;
    rules.part = static_cast<nordend::fs::RenameRules::Part>((flags >> 2U) % 3U);
    rules.padding = (flags >> 4U) % 10U;
    rules.start = static_cast<std::int8_t>(flags);

    std::vector<std::string> entries(fields.begin() + 3, fields.end());
    std::vector<nordend::fs::RenameItem> items;
    for (std::size_t i = 0; i < entries.size(); ++i) {
        if (i % 3 != 2) {  // some entries stay out of the selection
            const bool folder = i % 5 == 4;
            items.push_back(
                {.name = entries[i], .folder = folder, .regular = !folder && i % 7 != 6});
        }
    }
    // One name, also with the first item keeping its own: in a plan ready to go, no new name
    // meets another name of the folder, ASCII case aside (FAT would refuse it).
    const nordend::fs::RenamePlan one = nordend::fs::plan_one_name(items, fields[0], entries);
    const nordend::fs::RenamePlan kept = nordend::fs::plan_one_name(
        items, fields[0], entries, items.empty() ? std::string_view{} : items.front().name);
    const auto folded = [](std::string text) {
        for (char& c : text) {
            if (c >= 'A' && c <= 'Z') {
                c = static_cast<char>(c - 'A' + 'a');
            }
        }
        return text;
    };
    for (const nordend::fs::RenamePlan* plan : {&one, &kept}) {
        if (!plan->ready()) {
            continue;
        }
        std::vector<std::string> moved;
        std::vector<std::string> made;
        for (const nordend::fs::PlannedRename& item : plan->items) {
            if (item.to != item.from) {
                moved.push_back(item.from);
                made.push_back(folded(item.to));
                for (const auto& [from, to] : item.sidecars) {
                    moved.push_back(from);
                    made.push_back(folded(to));
                }
            }
        }
        std::vector<std::string> final_names = made;
        for (const std::string& entry : entries) {
            if (std::ranges::find(moved, entry) == moved.end()) {
                final_names.push_back(folded(entry));
            }
        }
        for (const std::string& name : made) {
            if (std::ranges::count(final_names, name) > 1) {
                __builtin_trap();
            }
        }
    }
    const auto folder_of = [](std::string_view path) {
        const std::size_t slash = path.rfind('/');
        return slash == std::string_view::npos ? std::string_view{} : path.substr(0, slash + 1);
    };
    for (const nordend::fs::RenamePlan& plan :
         {nordend::fs::plan_renames(items, rules, entries), one, kept}) {
        for (const nordend::fs::PlannedRename& item : plan.items) {
            if (item.problem.empty() && item.to != item.from) {
                const std::string_view from_folder = folder_of(item.from);
                const std::string_view to_folder = folder_of(item.to);
                const std::string_view to_name = std::string_view{item.to}.substr(to_folder.size());
                if (to_folder != from_folder || nordend::fs::name_problem(to_name)) {
                    __builtin_trap();
                }
            }
        }
    }
    return 0;
}
