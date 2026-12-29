#include "nordend/fs/batch_rename.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <dirent.h>
#include <fcntl.h>
#include <format>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <ranges>
#include <set>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>

#define PCRE2_CODE_UNIT_WIDTH 8
#include <pcre2.h>

#include "names.hpp"
#include "nordend/core/i18n.hpp"
#include "nordend/fs/measure.hpp"
#include "nordend/fs/operations.hpp"
#include "nordend/fs/places.hpp"

namespace nordend::fs {
namespace {

// A name is at most 255 bytes: patterns that need more than this on one give up on it.
constexpr std::uint32_t kMatchLimit = 100'000;
constexpr std::uint32_t kDepthLimit = 10'000;
constexpr std::uint32_t kHeapLimit = 1024;  // KiB
constexpr std::int64_t kMaxCount = 1'000'000'000;
constexpr int kMaxPadding = 9;

PCRE2_SPTR bytes(std::string_view text) {
    return reinterpret_cast<PCRE2_SPTR>(text.data());  // NOLINT(*-reinterpret-cast): PCRE2's type
}

std::string message(int code) {
    std::array<PCRE2_UCHAR, 256> buffer{};
    const int length = pcre2_get_error_message(code, buffer.data(), buffer.size());
    return length < 0 ? std::string{} : std::string(buffer.begin(), buffer.begin() + length);
}

// The template with "{n}" and "{name}" filled in.
std::string numbered(std::string_view numbering, std::string_view name, std::string_view number) {
    std::string filled;
    while (!numbering.empty()) {
        if (numbering.starts_with("{n}")) {
            filled += number;
            numbering.remove_prefix(3);
        } else if (numbering.starts_with("{name}")) {
            filled += name;
            numbering.remove_prefix(6);
        } else {
            filled += numbering.front();
            numbering.remove_prefix(1);
        }
    }
    return filled;
}

std::error_code last_error() { return {errno, std::generic_category()}; }

// renameat2() within the directory dir that fails with EEXIST instead of replacing to.
std::error_code rename_within(int dir, const std::string& from, const std::string& to) {
    if (renameat2(dir, from.c_str(), dir, to.c_str(), RENAME_NOREPLACE) == 0) {
        return {};
    }
    if (!no_rename_noreplace(errno)) {
        return last_error();
    }
    // A file system without RENAME_NOREPLACE (some network and FUSE ones): check, then rename.
    struct stat info{};
    if (fstatat(dir, to.c_str(), &info, AT_SYMLINK_NOFOLLOW) == 0) {
        return std::make_error_code(std::errc::file_exists);
    }
    return renameat(dir, from.c_str(), dir, to.c_str()) == 0 ? std::error_code{} : last_error();
}

// One entry's way through a batch: its name, the new one, and a hidden one between when it is
// part of a cycle (a swap).
struct Move {
    enum class At : std::uint8_t { from, temporary, to };

    std::string from;
    std::string to;
    std::string temporary;
    At at{At::from};

    [[nodiscard]] const std::string& name(At where) const {
        switch (where) {
            case At::from:
                return from;
            case At::temporary:
                return temporary;
            case At::to:
                break;
        }
        return to;
    }
};

// A rename done: which move, from where to where.
struct Step {
    std::size_t move{0};
    Move::At before{Move::At::from};
    Move::At after{Move::At::to};
};

// Undoes the steps done, the last first; says where an entry that cannot go back is.
std::vector<std::string> put_back(int dir, std::vector<Move>& moves,
                                  const std::vector<Step>& steps) {
    for (const Step& step : std::views::reverse(steps)) {
        Move& move = moves[step.move];
        if (move.at == step.after &&
            !rename_within(dir, move.name(step.after), move.name(step.before))) {
            move.at = step.before;
        }
    }
    std::vector<std::string> stranded;
    for (const Move& move : moves) {
        if (move.at != Move::At::from) {
            stranded.push_back(
                core::trf("“{}” could not be named “{}” again", move.name(move.at), move.from));
        }
    }
    return stranded;
}

// The names in the directory dir, read through its descriptor; error says why not.
std::vector<std::string> list(int dir, std::error_code& error) {
    std::vector<std::string> names;
    const int copy = fcntl(dir, F_DUPFD_CLOEXEC, 0);
    DIR* const stream = copy < 0 ? nullptr : fdopendir(copy);
    if (stream == nullptr) {
        error = last_error();
        if (copy >= 0) {
            close(copy);
        }
        return names;
    }
    rewinddir(stream);
    const auto started = std::chrono::steady_clock::now();
    errno = 0;
    while (const dirent* entry = readdir(stream)) {
        const std::string_view name{entry->d_name};
        if (name != "." && name != "..") {
            names.emplace_back(name);
        }
    }
    error = errno != 0 ? last_error() : cut_listing(started, dir);
    closedir(stream);
    return names;
}

// "Trip/" for "Trip/P1.ORF", "" for a name.
std::string_view folder_of(std::string_view path) { return path.substr(0, path.rfind('/') + 1); }

// Marks what is in the way of items, until nothing new is: a blocked item keeps its name and its
// sidecars theirs, which may block another one.
void block(std::vector<PlannedRename>& items, std::span<const std::string> entries) {
    const std::set<std::string_view> present(entries.begin(), entries.end());
    for (bool changed = true; changed;) {
        changed = false;
        std::set<std::string_view> leaving;
        std::map<std::string_view, int> taken;
        for (const PlannedRename& planned : items) {
            if (planned.problem.empty() && planned.to != planned.from) {
                leaving.insert(planned.from);
                ++taken[planned.to];
                for (const auto& [from, to] : planned.sidecars) {
                    leaving.insert(from);
                    ++taken[to];
                }
            }
        }
        const auto blocked = [&](const std::string& path) -> std::string {
            const std::string_view name = std::string_view{path}.substr(folder_of(path).size());
            if (const std::optional<std::string> why = name_problem(name)) {
                return *why;
            }
            if (present.contains(path) && !leaving.contains(path)) {
                return core::trf("{} already exists", name);
            }
            if (taken[path] > 1) {
                return core::tr("Another item would get this name");
            }
            return {};
        };
        for (PlannedRename& planned : items) {
            if (!planned.problem.empty() || planned.to == planned.from) {
                continue;
            }
            planned.problem = blocked(planned.to);
            for (const auto& [from, to] : planned.sidecars) {
                if (planned.problem.empty()) {
                    planned.problem = blocked(to);
                }
            }
            changed = changed || !planned.problem.empty();
        }
    }
}

std::string ascii_folded(std::string_view text) {
    std::string lower{text};
    for (char& c : lower) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return lower;
}

const pcre2_code* unicode_fold_pattern() {
    using Code = std::unique_ptr<pcre2_code, decltype(&pcre2_code_free)>;
    static const Code kCompiled = [] {
        int error = 0;
        PCRE2_SIZE offset = 0;
        constexpr std::string_view pattern = ".++";
        return Code{pcre2_compile(bytes(pattern), pattern.size(),
                                  PCRE2_DOTALL | PCRE2_UTF | PCRE2_MATCH_INVALID_UTF, &error,
                                  &offset, nullptr),
                    &pcre2_code_free};
    }();
    return kCompiled.get();
}

}  // namespace

// Unicode simple case folding (CaseFolding.txt through PCRE2), with a fast path for pure ASCII.
// Invalid UTF-8 bytes stay untouched while valid UTF-8 runs around them are folded.
std::string folded(std::string_view text) {
    if (std::ranges::all_of(text,
                            [](char c) { return (static_cast<unsigned char>(c) & 0x80U) == 0; })) {
        return ascii_folded(text);
    }
    const pcre2_code* const code = unicode_fold_pattern();
    if (code == nullptr) {
        return ascii_folded(text);
    }
    constexpr std::string_view replacement = R"(\L$0)";
    constexpr std::uint32_t options =
        PCRE2_SUBSTITUTE_GLOBAL | PCRE2_SUBSTITUTE_EXTENDED | PCRE2_SUBSTITUTE_OVERFLOW_LENGTH;
    std::vector<PCRE2_UCHAR> out(text.size() + 16);
    PCRE2_SIZE length = 0;
    int result = PCRE2_ERROR_NOMEMORY;
    for (int attempt = 0; attempt < 2 && result == PCRE2_ERROR_NOMEMORY; ++attempt) {
        out.resize(std::max<std::size_t>(out.size(), length));
        length = out.size();
        result = pcre2_substitute(code, bytes(text), text.size(), 0, options, nullptr, nullptr,
                                  bytes(replacement), replacement.size(), out.data(), &length);
    }
    if (result < 0) {
        return ascii_folded(text);
    }
    return std::string(out.begin(), out.begin() + static_cast<std::ptrdiff_t>(length));
}

bool only_case_differs(std::string_view a, std::string_view b) {
    if (a == b) {
        return false;
    }
    int error = 0;
    PCRE2_SIZE offset = 0;
    const std::unique_ptr<pcre2_code, decltype(&pcre2_code_free)> code{
        pcre2_compile(bytes(a), a.size(),
                      PCRE2_LITERAL | PCRE2_CASELESS | PCRE2_UTF | PCRE2_MATCH_INVALID_UTF |
                          PCRE2_ANCHORED | PCRE2_ENDANCHORED,
                      &error, &offset, nullptr),
        &pcre2_code_free};
    if (!code) {  // not UTF-8: ASCII letters only
        const auto lower = [](char c) {
            return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
        };
        return std::ranges::equal(a, b, [&](char x, char y) { return lower(x) == lower(y); });
    }
    const std::unique_ptr<pcre2_match_data, decltype(&pcre2_match_data_free)> match{
        pcre2_match_data_create_from_pattern(code.get(), nullptr), &pcre2_match_data_free};
    return match && pcre2_match(code.get(), bytes(b), b.size(), 0, 0, match.get(), nullptr) >= 0;
}

struct NamePattern::Compiled {
    std::unique_ptr<pcre2_code, decltype(&pcre2_code_free)> code{nullptr, &pcre2_code_free};
    std::unique_ptr<pcre2_match_context, decltype(&pcre2_match_context_free)> context{
        nullptr, &pcre2_match_context_free};
};

NamePattern NamePattern::compile(std::string_view pattern, Options options) {
    NamePattern made;
    made.regex_ = options.regex;
    if (pattern.empty()) {
        return made;
    }
    if (pattern.size() > kMaxLength) {
        made.error_ = core::trf("The pattern is too long ({} bytes at most)", kMaxLength);
        return made;
    }
    // UTF-8, names that are not valid UTF-8 searched too; \w and the like Unicode's. Plain text
    // takes no UCP (PCRE2_LITERAL refuses it); its case is folded by Unicode all the same.
    std::uint32_t flags = PCRE2_MATCH_INVALID_UTF;
    flags |= options.regex ? PCRE2_UCP : PCRE2_LITERAL;
    if (options.ignore_case) {
        flags |= PCRE2_CASELESS;
    }
    auto compiled = std::make_shared<Compiled>();
    int code = 0;
    PCRE2_SIZE offset = 0;
    compiled->code.reset(
        pcre2_compile(bytes(pattern), pattern.size(), flags, &code, &offset, nullptr));
    if (!compiled->code) {
        // Counted in characters, not bytes.
        const auto at = std::ranges::count_if(pattern.substr(0, offset), [](char c) {
            return (static_cast<unsigned char>(c) & 0xC0U) != 0x80U;
        });
        made.error_ =
            core::trf("The pattern is not valid at character {}: {}", at + 1, message(code));
        return made;
    }
    compiled->context.reset(pcre2_match_context_create(nullptr));
    if (!compiled->context) {
        made.error_ = message(PCRE2_ERROR_NOMEMORY);
        return made;
    }
    pcre2_set_match_limit(compiled->context.get(), kMatchLimit);
    pcre2_set_depth_limit(compiled->context.get(), kDepthLimit);
    pcre2_set_heap_limit(compiled->context.get(), kHeapLimit);
    made.compiled_ = std::move(compiled);
    return made;
}

NamePattern::Replaced NamePattern::replace(std::string_view text,
                                           std::string_view replacement) const {
    if (!compiled_) {
        return {.text = std::string{text}, .problem = {}};
    }
    std::uint32_t options = PCRE2_SUBSTITUTE_GLOBAL | PCRE2_SUBSTITUTE_OVERFLOW_LENGTH;
    // A group that took no part in the match ("(IMG)?") inserts nothing, as in sed and Perl.
    options |= regex_ ? PCRE2_SUBSTITUTE_UNSET_EMPTY : PCRE2_SUBSTITUTE_LITERAL;
    std::vector<PCRE2_UCHAR> out(text.size() + replacement.size() + 1);
    PCRE2_SIZE length = 0;
    int result = PCRE2_ERROR_NOMEMORY;
    for (int attempt = 0; attempt < 2 && result == PCRE2_ERROR_NOMEMORY; ++attempt) {
        out.resize(std::max<std::size_t>(out.size(), length));
        length = out.size();
        result = pcre2_substitute(compiled_->code.get(), bytes(text), text.size(), 0, options,
                                  nullptr, compiled_->context.get(), bytes(replacement),
                                  replacement.size(), out.data(), &length);
    }
    switch (result) {
        case PCRE2_ERROR_MATCHLIMIT:
        case PCRE2_ERROR_DEPTHLIMIT:
        case PCRE2_ERROR_HEAPLIMIT:
            return {.text = {}, .problem = core::tr("The pattern takes too long on this name")};
        default:
            break;
    }
    if (result < 0) {
        return {.text = {},
                .problem = core::trf("The replacement is not valid: {}", message(result))};
    }
    return {.text = std::string(out.begin(), out.begin() + static_cast<std::ptrdiff_t>(length)),
            .problem = {}};
}

bool RenamePlan::ready() const {
    return error.empty() &&
           std::ranges::any_of(items,
                               [](const PlannedRename& item) { return item.to != item.from; }) &&
           std::ranges::all_of(items,
                               [](const PlannedRename& item) { return item.problem.empty(); });
}

RenamePlan plan_renames(std::span<const RenameItem> items, const RenameRules& rules,
                        std::span<const std::string> entries) {
    RenamePlan plan;
    const NamePattern pattern =
        NamePattern::compile(rules.find, {.regex = rules.regex, .ignore_case = rules.ignore_case});
    if (!pattern.error().empty()) {
        plan.error = pattern.error();
        return plan;
    }

    // Find and replace, keeping the name and the extension apart for the numbering.
    struct Draft {
        const RenameItem* item{nullptr};
        std::string_view folder;
        std::string stem;
        std::string extension;
        std::vector<std::string> sidecars;
        std::string problem;
    };

    const SidecarIndex index{entries};
    std::vector<Draft> drafts;
    drafts.reserve(items.size());
    for (const RenameItem& item : items) {
        const auto split = [&item](std::string_view name) {
            return item.folder ? std::pair{name, std::string_view{}} : split_extension(name);
        };
        const std::string_view folder = folder_of(item.name);
        const std::string_view name = std::string_view{item.name}.substr(folder.size());
        const auto [stem, extension] = split(name);
        Draft draft{.item = &item,
                    .folder = folder,
                    .stem = std::string{stem},
                    .extension = std::string{extension},
                    .sidecars = {},
                    .problem = {}};
        if (!rules.find.empty()) {
            NamePattern::Replaced replaced;
            switch (rules.part) {
                case RenameRules::Part::name:
                    replaced = pattern.replace(stem, rules.replace);
                    draft.stem = replaced.text;
                    break;
                case RenameRules::Part::extension:
                    if (!extension.empty()) {
                        // "tar.gz" with "gz" taken out is "tar", not "tar.": no empty parts.
                        replaced = pattern.replace(extension.substr(1), rules.replace);
                        draft.extension.clear();
                        for (const auto part : std::views::split(replaced.text, '.')) {
                            if (!part.empty()) {
                                draft.extension.append(".").append(
                                    std::string_view{part.begin(), part.end()});
                            }
                        }
                    }
                    break;
                case RenameRules::Part::both: {
                    replaced = pattern.replace(name, rules.replace);
                    const auto [new_stem, new_extension] = split(replaced.text);
                    draft.stem = new_stem;
                    draft.extension = new_extension;
                    break;
                }
            }
            draft.problem = std::move(replaced.problem);
        }
        if (!item.folder && item.regular) {
            draft.sidecars = index.of(item.name);
        }
        drafts.push_back(std::move(draft));
    }
    // A photo that gets a new name takes its sidecars along, those selected too: they are not
    // renamed on their own.
    std::unordered_set<std::string_view> selected;
    selected.reserve(items.size());
    for (const RenameItem& item : items) {
        selected.insert(item.name);
    }
    std::unordered_set<std::string_view> followers;
    for (const Draft& draft : drafts) {
        if (!draft.problem.empty() ||
            (rules.numbering.empty() && std::format("{}{}{}", draft.folder, draft.stem,
                                                    draft.extension) == draft.item->name)) {
            continue;
        }
        for (const std::string& sidecar : draft.sidecars) {
            if (const auto it = selected.find(sidecar); it != selected.end()) {
                followers.insert(*it);
            }
        }
    }
    const std::int64_t step = std::clamp(rules.step, -kMaxCount, kMaxCount);
    const int padding = std::clamp(rules.padding, 0, kMaxPadding);
    std::int64_t number = std::clamp(rules.start, -kMaxCount, kMaxCount);
    for (Draft& draft : drafts) {
        const std::string& from = draft.item->name;
        if (followers.contains(from)) {
            continue;
        }
        PlannedRename planned{.from = from, .to = from, .sidecars = {}, .problem = draft.problem};
        if (!rules.numbering.empty()) {
            const std::string digits =
                padding == 0 ? std::to_string(number) : std::format("{:0{}}", number, padding);
            draft.stem = numbered(rules.numbering, draft.stem, digits);
            number += step;
        }
        if (planned.problem.empty()) {
            planned.to = std::format("{}{}{}", draft.folder, draft.stem, draft.extension);
        }
        if (planned.problem.empty() && planned.to != from) {
            if (draft.stem.empty()) {
                planned.problem = core::tr("A name cannot be empty");  // not ".jpg", a hidden file
            } else if (const std::optional<std::string> why =
                           name_problem(draft.stem + draft.extension)) {
                planned.problem = *why;
            } else {
                for (const std::string& sidecar : draft.sidecars) {
                    planned.sidecars.emplace_back(sidecar, sidecar_name(sidecar, from, planned.to));
                }
            }
        }
        plan.items.push_back(std::move(planned));
    }
    block(plan.items, entries);
    return plan;
}

RenamePlan plan_one_name(std::span<const RenameItem> items, std::string_view name,
                         std::span<const std::string> entries, std::string_view keep) {
    std::unordered_set<std::string_view> selected;
    for (const RenameItem& item : items) {
        selected.insert(item.name);
    }
    const SidecarIndex index{entries};
    std::vector<std::vector<std::string>> sidecars(items.size());
    std::set<std::string, std::less<>> followers;
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (!items[i].folder && items[i].regular) {
            sidecars[i] = index.of(items[i].name);
            std::ranges::copy_if(
                sidecars[i], std::inserter(followers, followers.end()),
                [&](const std::string& sidecar) { return selected.contains(sidecar); });
        }
    }
    const auto extension = [](const RenameItem& item) {
        const std::string_view path = item.name;
        return item.folder ? std::string_view{}
                           : split_extension(path.substr(folder_of(path).size())).second;
    };
    // Names of entries that go, folded: one of them spelled otherwise is in the way where case
    // does not count, until it goes, which rename_batch() does not wait for.
    std::set<std::string_view> leaving;
    std::unordered_map<std::string, std::vector<std::string_view>> leaving_folded;
    std::map<std::string, int> sharing;  // items to each extension, folded
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (!followers.contains(items[i].name)) {
            leaving.insert(items[i].name);
            leaving.insert(sidecars[i].begin(), sidecars[i].end());
            ++sharing[folded(extension(items[i]))];
        }
    }
    for (const std::string_view gone : leaving) {
        leaving_folded[folded(gone)].push_back(gone);
    }
    // Names that stay in the folder, then those given: what darktable sidecars go with.
    std::unordered_set<std::string> present;
    for (const std::string& entry : entries) {
        if (!leaving.contains(entry)) {
            present.insert(entry);
        }
    }
    // The photos, folded, whose darktable sidecar a file called xmp is, as sidecars_of() has it:
    // "a.jpg.xmp" a.jpg's; a duplicate's "a_01.jpg.xmp" a.jpg's too, unless "a_01.jpg" is there.
    const auto owners = [&present](std::string_view xmp) {
        std::vector<std::string> found;
        if (!xmp.ends_with(".xmp")) {
            return found;
        }
        const std::string_view photo = xmp.substr(0, xmp.size() - 4);
        found.push_back(folded(photo));
        const auto [stem, suffix] = split_last_extension(photo);
        if (const std::size_t mark = stem.rfind('_');
            !suffix.empty() && !present.contains(std::string{photo}) &&
            mark != std::string_view::npos && stem.size() - mark > 2 &&
            std::ranges::all_of(stem.substr(mark + 1),
                                [](char c) { return c >= '0' && c <= '9'; })) {
            found.push_back(folded(std::format("{}{}", stem.substr(0, mark), suffix)));
        }
        return found;
    };
    // Entries that stay, folded, and the names whose sidecars are there: anything given such a
    // name, a folder too (sidecars_of() reads the names), would change whose sidecar is whose.
    std::unordered_set<std::string> staying;
    std::unordered_set<std::string> owned;
    for (const std::string& entry : entries) {
        if (!leaving.contains(entry)) {
            staying.insert(folded(entry));
            for (std::string& owner : owners(entry)) {
                owned.insert(std::move(owner));
            }
        }
    }
    const auto numbered_name = [&](std::size_t i, int number) {
        const std::string_view folder = folder_of(items[i].name);
        const std::string_view suffix = extension(items[i]);
        return number == 0 ? std::format("{}{}{}", folder, name, suffix)
                           : std::format("{}{} {}{}", folder, name, number, suffix);
    };
    // The item to keep must be one that has the name and is not a sidecar following its photo;
    // else nothing changes.
    if (!keep.empty() &&
        std::ranges::none_of(std::views::iota(std::size_t{0}, items.size()), [&](std::size_t i) {
            return items[i].name == keep && !followers.contains(keep) &&
                   numbered_name(i, 0) == keep;
        })) {
        RenamePlan unchanged;
        for (const RenameItem& item : items) {
            if (!followers.contains(item.name)) {
                unchanged.items.push_back(
                    {.from = item.name, .to = item.name, .sidecars = {}, .problem = {}});
            }
        }
        return unchanged;
    }
    // An item that has the name already and keeps it, its sidecars theirs: one alone with its
    // extension, and the one to keep.
    std::unordered_map<std::string, std::size_t> kept;
    std::map<std::string, int> next;  // the number each extension's next item tries first
    for (std::size_t i = 0; i < items.size(); ++i) {
        const bool keeper = !keep.empty() && items[i].name == keep;
        if (followers.contains(items[i].name) || numbered_name(i, 0) != items[i].name ||
            (!keeper && sharing[folded(extension(items[i]))] != 1)) {
            continue;
        }
        if (keeper) {
            next[folded(extension(items[i]))] = 2;
        }
        kept.emplace(folded(items[i].name), i);
        present.insert(items[i].name);
        for (std::string& owner : owners(items[i].name)) {
            owned.insert(std::move(owner));
        }
        for (const std::string& sidecar : sidecars[i]) {
            kept.emplace(folded(sidecar), i);
            present.insert(sidecar);
        }
    }

    RenamePlan plan;
    std::unordered_set<std::string> given;  // new names so far, sidecars' too, folded
    for (std::size_t i = 0; i < items.size(); ++i) {
        const std::string& from = items[i].name;
        if (followers.contains(from)) {
            continue;
        }
        const std::string key = folded(extension(items[i]));
        const auto elsewhere = [&](const std::string& folded_name) {
            const auto keeper = kept.find(folded_name);
            return staying.contains(folded_name) || given.contains(folded_name) ||
                   (keeper != kept.end() && keeper->second != i);
        };
        // wanted, the new name of the entry called current: free of anything else, in any case.
        const auto takes = [&](const std::string& wanted, std::string_view current) {
            const std::string key_name = folded(wanted);
            if (elsewhere(key_name) || owned.contains(key_name)) {
                return false;
            }
            const auto it = leaving_folded.find(key_name);
            return it == leaving_folded.end() ||
                   std::ranges::all_of(it->second, [&](std::string_view held) {
                       return held == wanted || held == current;
                   });
        };
        // Named like a sidecar, it is the sidecar only of what it goes with: photo, when given.
        const auto belongs = [&](const std::string& xmp, std::string_view photo) {
            const std::string mine = folded(photo);
            return std::ranges::all_of(owners(xmp), [&](const std::string& owner) {
                return owner == mine || !elsewhere(owner);
            });
        };
        // A name like a sidecar's has none of its own: an item with sidecars cannot take one.
        const auto free = [&](const std::string& candidate) {
            return takes(candidate, from) && belongs(candidate, {}) &&
                   (sidecars[i].empty() || !candidate.ends_with(".xmp")) &&
                   std::ranges::all_of(sidecars[i], [&](const std::string& sidecar) {
                       const std::string moved = sidecar_name(sidecar, from, candidate);
                       return takes(moved, sidecar) && belongs(moved, candidate);
                   });
        };
        const auto keeper = kept.find(folded(from));
        // A sidecar of a photo that stays keeps its name: renamed, it would leave the photo.
        const bool attached =
            !items[i].folder && std::ranges::any_of(owners(from), [&](const std::string& owner) {
                return staying.contains(owner);
            });
        const bool keeps = attached || (keeper != kept.end() && keeper->second == i);
        int number = sharing[key] > 1 ? std::max(next[key], 1) : 0;  // 0: no number
        while (!keeps && !free(numbered_name(i, number))) {
            number = std::max(number + 1, 2);
        }
        if (!keeps) {
            next[key] = number + 1;
        }
        PlannedRename planned{.from = from,
                              .to = keeps ? from : numbered_name(i, number),
                              .sidecars = {},
                              .problem = {}};
        const auto give = [&](const std::string& to) {
            given.insert(folded(to));
            present.insert(to);
            for (std::string& owner : owners(to)) {
                owned.insert(std::move(owner));
            }
        };
        give(planned.to);
        for (const std::string& sidecar : sidecars[i]) {
            given.insert(folded(sidecar_name(sidecar, from, planned.to)));
            present.insert(sidecar_name(sidecar, from, planned.to));
        }
        if (planned.to != from) {
            if (name.empty()) {
                planned.problem = core::tr("A name cannot be empty");
            } else if (const std::optional<std::string> why = name_problem(
                           std::string_view{planned.to}.substr(folder_of(from).size()))) {
                planned.problem = *why;
            } else {
                for (const std::string& sidecar : sidecars[i]) {
                    planned.sidecars.emplace_back(sidecar, sidecar_name(sidecar, from, planned.to));
                }
            }
        }
        plan.items.push_back(std::move(planned));
    }
    block(plan.items, entries);
    return plan;
}

namespace {

// What moves together: a change, and the sidecars that follow it.
using Unit = std::vector<NameChange>;

// moved takes a unit for each change; without it sidecars stay. root: as in rename_paths().
BatchRenamed rename_in(const std::filesystem::path& root, const std::filesystem::path& directory,
                       std::span<const NameChange> changes, std::vector<Unit>* moved) {
    BatchRenamed result;
    std::set<std::string_view> froms;
    for (const NameChange& change : changes) {
        for (const std::string& name : {change.from, change.to}) {
            if (const std::optional<std::string> why = name_problem(name)) {
                result.problem = core::trf("Cannot rename {}: {}", change.from, *why);
                return result;
            }
        }
        if (!froms.insert(change.from).second) {
            result.problem = core::trf("Cannot rename {}: {}", change.from,
                                       std::make_error_code(std::errc::invalid_argument).message());
            return result;
        }
    }
    std::error_code unopened;
    const int dir = open_below(root, directory, unopened);
    if (dir < 0) {
        result.problem =
            core::trf("Cannot rename in {}: {}", directory.filename().string(), unopened.message());
        return result;
    }

    struct Closer {
        int fd;

        explicit Closer(int owned) : fd{owned} {}

        Closer(const Closer&) = delete;
        Closer& operator=(const Closer&) = delete;
        Closer(Closer&&) = delete;
        Closer& operator=(Closer&&) = delete;

        ~Closer() { close(fd); }
    } const closer{dir};

    // Each entry, and the sidecars a regular file has now (unless they are changes of their own).
    std::error_code unread;
    const std::vector<std::string> names = list(dir, unread);
    if (unread) {
        result.problem =
            core::trf("Cannot rename in {}: {}", directory.filename().string(), unread.message());
        return result;
    }
    const SidecarIndex sidecars{names};
    std::vector<Move> moves;
    for (const NameChange& change : changes) {
        if (change.from == change.to) {
            continue;
        }
        moves.push_back({.from = change.from, .to = change.to, .temporary = {}});
        if (moved != nullptr) {
            moved->push_back({change});
        }
        struct stat info{};
        if (fstatat(dir, change.from.c_str(), &info, AT_SYMLINK_NOFOLLOW) != 0) {
            result.problem = core::trf("Cannot rename {}: {}", change.from, last_error().message());
            return result;
        }
        if (moved == nullptr || !S_ISREG(info.st_mode)) {
            continue;
        }
        for (auto& [sidecar, renamed] : sidecar_renames(sidecars, change.from, change.to)) {
            if (!froms.contains(sidecar)) {
                moved->back().push_back({.from = sidecar, .to = renamed});
                moves.push_back(
                    {.from = std::move(sidecar), .to = std::move(renamed), .temporary = {}});
                ++result.sidecars;
            }
        }
    }

    // A move runs once nothing stands on its folded target name; cycles step aside via a hidden
    // name.
    std::unordered_set<std::string_view> exact_targets;
    std::vector<std::string> from_folded;
    std::vector<std::string> to_folded;
    from_folded.reserve(moves.size());
    to_folded.reserve(moves.size());
    std::unordered_map<std::string, std::size_t> standing;  // folded name -> moves still on it
    for (std::size_t i = 0; i < moves.size(); ++i) {
        if (!exact_targets.insert(moves[i].to).second) {  // two want it, a sidecar's perhaps
            result.problem = core::trf("{} already exists", moves[i].to);
            result.sidecars = 0;
            return result;
        }
        from_folded.push_back(folded(moves[i].from));
        to_folded.push_back(folded(moves[i].to));
        ++standing[from_folded.back()];
    }
    std::unordered_map<std::string, std::vector<std::size_t>> waiting;
    std::vector<std::size_t> blocked(moves.size(), 0);
    std::vector<Step> steps;
    std::vector<std::size_t> ready;
    for (std::size_t i = 0; i < moves.size(); ++i) {
        const auto it = standing.find(to_folded[i]);
        std::size_t blockers = it == standing.end() ? 0 : it->second;
        if (blockers > 0 && from_folded[i] == to_folded[i]) {
            --blockers;  // a move never waits for itself
        }
        blocked[i] = blockers;
        if (blockers == 0) {
            ready.push_back(i);
        } else {
            waiting[to_folded[i]].push_back(i);
        }
    }
    // The move leaves its name for the hidden or the new one; any move waiting for it may go.
    const auto step = [&](std::size_t i, Move::At after) -> std::error_code {
        Move& move = moves[i];
        if (const std::error_code error =
                rename_within(dir, move.name(move.at), move.name(after))) {
            return error;
        }
        steps.push_back({.move = i, .before = move.at, .after = after});
        if (move.at == Move::At::from) {
            --standing[from_folded[i]];
            if (const auto next = waiting.find(from_folded[i]); next != waiting.end()) {
                for (const std::size_t w : next->second) {
                    if (w != i && blocked[w] > 0) {
                        --blocked[w];
                        if (blocked[w] == 0) {
                            ready.push_back(w);
                        }
                    }
                }
            }
        }
        move.at = after;
        return {};
    };
    // A hidden name for a move, tried until one is free.
    std::random_device random;
    const auto hide = [&](std::size_t i) {
        std::error_code error = std::make_error_code(std::errc::file_exists);
        for (int attempt = 0; attempt < 16 && error == std::errc::file_exists; ++attempt) {
            moves[i].temporary = hidden_name(random);
            error = step(i, Move::At::temporary);
        }
        return error;
    };
    const auto give_up = [&](const Move& move, const std::string& name, std::error_code error) {
        result.problem = error == std::errc::file_exists
                             ? core::trf("{} already exists", name)
                             : core::trf("Cannot rename {}: {}", move.from, error.message());
        result.stranded = put_back(dir, moves, steps);
        result.sidecars = 0;
        return result;
    };
    // The names as the folder spells them, looked up only for a change of case.
    std::optional<std::unordered_set<std::string_view>> listed;
    const auto spelled = [&]() -> const std::unordered_set<std::string_view>& {
        if (!listed) {
            listed.emplace(names.begin(), names.end());
        }
        return *listed;
    };
    using FileId = std::pair<dev_t, ino_t>;
    std::optional<std::map<FileId, std::vector<std::size_t>>> by_inode;
    const auto inode_table = [&] -> const std::map<FileId, std::vector<std::size_t>>& {
        if (!by_inode) {
            by_inode.emplace();
            for (std::size_t j = 0; j < moves.size(); ++j) {
                if (moves[j].at != Move::At::from) {
                    continue;
                }
                struct stat info{};
                if (fstatat(dir, moves[j].from.c_str(), &info, AT_SYMLINK_NOFOLLOW) == 0) {
                    (*by_inode)[{info.st_dev, info.st_ino}].push_back(j);
                }
            }
        }
        return *by_inode;
    };
    std::size_t done = 0;
    std::size_t cycle = 0;  // where to look for a cycle to break
    while (done < moves.size()) {
        while (!ready.empty()) {
            const std::size_t i = ready.back();
            ready.pop_back();
            std::error_code error = step(i, Move::At::to);
            // "a.JPG" to "a.jpg" where case does not count: the new name is the entry itself.
            if (error == std::errc::file_exists && !spelled().contains(moves[i].to)) {
                if (moves[i].at == Move::At::from &&
                    only_case_differs(moves[i].from, moves[i].to) &&
                    same_file(dir, moves[i].from.c_str(), moves[i].to.c_str())) {
                    error = hide(i);
                    if (!error) {
                        error = step(i, Move::At::to);
                    }
                } else {
                    // Fallback when disk-specific case folding collides with another waiting move.
                    struct stat target_info{};
                    if (fstatat(dir, moves[i].to.c_str(), &target_info, AT_SYMLINK_NOFOLLOW) == 0) {
                        const auto& table = inode_table();
                        if (const auto it = table.find({target_info.st_dev, target_info.st_ino});
                            it != table.end()) {
                            for (const std::size_t j : it->second) {
                                if (j != i && moves[j].at == Move::At::from) {
                                    error = hide(j);
                                    if (error) {
                                        break;
                                    }
                                    error = step(i, Move::At::to);
                                    if (error != std::errc::file_exists) {
                                        break;
                                    }
                                }
                            }
                        }
                    }
                }
            }
            if (error) {
                return give_up(moves[i], moves[i].to, error);
            }
            ++done;
        }
        if (done == moves.size()) {
            break;
        }
        // Only cycles are left, each move waiting for another: one of them steps aside.
        while (cycle < moves.size() && moves[cycle].at != Move::At::from) {
            ++cycle;
        }
        if (cycle == moves.size()) {
            return give_up(moves.front(), moves.front().to,
                           std::make_error_code(std::errc::invalid_argument));
        }
        if (const std::error_code error = hide(cycle)) {
            return give_up(moves[cycle], moves[cycle].temporary, error);
        }
    }
    for (const NameChange& change : changes) {
        if (change.from != change.to) {
            result.renamed.push_back(change);
        }
    }
    return result;
}

}  // namespace

BatchRenamed rename_batch(const std::filesystem::path& directory,
                          std::span<const NameChange> changes,
                          const std::filesystem::path& mount_table) {
    const std::string mounts = read_proc_file(mount_table);
    if (is_phone_path(mounts, directory)) {
        BatchRenamed result;
        result.problem = phone_read_only_text();
        return result;
    }
    if (is_phone_mount_root(mounts, directory)) {
        for (const NameChange& change : changes) {
            if (is_phone_path(mounts, directory / change.from, false) ||
                is_phone_path(mounts, directory / change.to, false)) {
                BatchRenamed result;
                result.problem = phone_read_only_text();
                return result;
            }
        }
    }
    std::vector<Unit> moved;
    return rename_in({}, directory, changes, &moved);
}

namespace {

struct FolderChanges {
    std::filesystem::path folder;
    std::vector<NameChange> names;
    std::vector<Unit> moved{};
};

// Gives the old names back, to as many as can have them, and only to what was moved: a sidecar
// that was there before stays. The rest go to failed.
void rename_back(const std::filesystem::path& root, const FolderChanges& done,
                 PathsRenamed& failed) {
    std::vector<Unit> left;
    std::vector<NameChange> all;
    for (const Unit& unit : done.moved) {
        Unit back;
        for (const NameChange& name : unit) {
            back.push_back({.from = name.to, .to = name.from});
        }
        all.insert(all.end(), back.begin(), back.end());
        left.push_back(std::move(back));
    }
    if (rename_in(root, done.folder, all, nullptr).problem.empty()) {
        return;
    }
    // One by one, again while that frees a name another one waits for.
    for (std::size_t before = left.size() + 1; left.size() < before;) {
        before = left.size();
        std::erase_if(left, [&](const Unit& unit) {
            return rename_in(root, done.folder, unit, nullptr).problem.empty();
        });
    }
    for (const Unit& unit : left) {
        const NameChange& name = unit.front();
        failed.renamed.push_back({.from = done.folder / name.to, .to = done.folder / name.from});
        failed.stranded.push_back(
            core::trf("“{}” could not be named “{}” again", name.from, name.to));
    }
}

}  // namespace

PathsRenamed rename_paths(const std::filesystem::path& root, std::span<const PlacedItem> changes,
                          const std::filesystem::path& mount_table) {
    PathsRenamed result;
    result.root = root;
    std::vector<FolderChanges> folders;
    std::unordered_map<std::string, std::size_t> places;
    for (const PlacedItem& change : changes) {
        std::filesystem::path folder = change.from.parent_path();
        if (change.to.parent_path() != folder) {
            result.problem = core::trf("Cannot rename {}: {}", change.from.filename().string(),
                                       std::make_error_code(std::errc::invalid_argument).message());
            return result;
        }
        const auto [it, added] = places.try_emplace(folder.string(), folders.size());
        if (added) {
            folders.push_back({.folder = std::move(folder), .names = {}});
        }
        folders[it->second].names.push_back(
            {.from = change.from.filename().string(), .to = change.to.filename().string()});
    }
    const std::string mounts = read_proc_file(mount_table);
    for (const FolderChanges& at : folders) {
        if (is_phone_path(mounts, at.folder)) {
            result.problem = phone_read_only_text();
            return result;
        }
        if (is_phone_mount_root(mounts, at.folder)) {
            for (const NameChange& change : at.names) {
                if (is_phone_path(mounts, at.folder / change.from, false) ||
                    is_phone_path(mounts, at.folder / change.to, false)) {
                    result.problem = phone_read_only_text();
                    return result;
                }
            }
        }
    }
    for (std::size_t i = 0; i < folders.size(); ++i) {
        FolderChanges& at = folders[i];
        BatchRenamed done = rename_in(root, at.folder, at.names, &at.moved);
        if (done.problem.empty()) {
            result.sidecars += done.sidecars;
            for (const NameChange& name : done.renamed) {
                result.renamed.push_back(
                    {.from = at.folder / name.from, .to = at.folder / name.to});
            }
            continue;
        }
        PathsRenamed failed;
        failed.root = root;
        failed.problem = std::move(done.problem);
        failed.stranded = std::move(done.stranded);
        while (i-- > 0) {
            rename_back(root, folders[i], failed);
        }
        std::ranges::reverse(failed.renamed);  // what is inside a folder before it again
        return failed;
    }
    return result;
}

std::vector<std::string> paths_beside(const std::filesystem::path& root,
                                      std::span<const RenameItem> paths) {
    std::vector<std::string> beside;
    std::unordered_set<std::string_view> seen;
    for (const RenameItem& item : paths) {
        const std::string_view folder = folder_of(item.name);
        if (!seen.insert(folder).second) {
            continue;
        }
        std::error_code error;
        for (std::filesystem::directory_iterator at{root / folder, error}, end; !error && at != end;
             at.increment(error)) {
            beside.push_back(std::format("{}{}", folder, at->path().filename().string()));
        }
    }
    return beside;
}

}  // namespace nordend::fs
