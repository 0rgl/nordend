#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <sys/mman.h>
#include <unistd.h>
#include <unordered_map>
#include <utility>
#include <vector>

#include "nordend/archive/archive.hpp"
#include "nordend/core/i18n.hpp"
#include "nordend/formats/archive/archive.hpp"
#include "output.hpp"
#include "xml.hpp"

namespace nordend::formats::document {
namespace {

constexpr std::uint32_t kMaxZipEntries = 4096;
constexpr std::uint32_t kMaxZipPathBytes = 1024;
constexpr std::uint64_t kMaxMemberBytes = std::uint64_t{4} * 1024 * 1024;
constexpr std::uint64_t kMaxTotalUnpacked = std::uint64_t{8} * 1024 * 1024;
constexpr std::uint64_t kMaxBombRatio = 200;
constexpr std::uint64_t kBombRatioFloor = std::uint64_t{256} * 1024;
constexpr std::size_t kMaxSharedStrings = 100'000;
constexpr std::size_t kMaxSheets = 16;
constexpr std::size_t kMaxSlides = 100;
constexpr std::size_t kMaxParaBytes = 65'536;
constexpr std::size_t kMaxDeferred = 64;
constexpr std::size_t kMaxChapters = 32;
// Enough UTF-8 bytes for kMaxColWidth code points plus surrounding spaces.
constexpr std::size_t kMaxCellBytes = (kMaxColWidth * 4) + 16;

void append_capped(std::string& dst, std::string_view src, std::size_t cap) {
    if (dst.size() >= cap || src.empty()) {
        return;
    }
    dst.append(src.substr(0, cap - dst.size()));
}

struct ZipReader {
    int fd{-1};
    std::vector<nordend::archive::Entry> entries;
    std::uint64_t unpacked_so_far{0};
    bool rejected_bomb{false};

    [[nodiscard]] const nordend::archive::Entry* find(std::string_view path) const {
        for (const nordend::archive::Entry& entry : entries) {
            if (entry.path == path && entry.type == nordend::archive::Type::file) {
                return &entry;
            }
        }
        return nullptr;
    }

    [[nodiscard]] std::optional<std::string> read_entry(const nordend::archive::Entry& entry) {
        if (entry.type != nordend::archive::Type::file ||
            entry.unreadable != nordend::archive::Unreadable::none) {
            return std::nullopt;
        }
        const std::uint64_t remaining =
            unpacked_so_far < kMaxTotalUnpacked ? kMaxTotalUnpacked - unpacked_so_far : 0;
        const std::uint64_t cap = std::min(kMaxMemberBytes, remaining);
        if (cap == 0 || entry.size > cap) {
            rejected_bomb = true;
            return std::nullopt;
        }
        if (entry.size > kBombRatioFloor &&
            (entry.packed == 0 || entry.size / entry.packed > kMaxBombRatio)) {
            rejected_bomb = true;
            return std::nullopt;
        }
        const int memfd = ::memfd_create("nordend-doc", MFD_CLOEXEC);
        if (memfd < 0) {
            return std::nullopt;
        }
        const nordend::archive::Read res = nordend::formats::archive::read_entry(
            fd, nordend::archive::Format::zip, entry, memfd, cap);
        if (res.failure != nordend::archive::Failure::none) {
            if (res.failure == nordend::archive::Failure::too_large) {
                rejected_bomb = true;
            }
            ::close(memfd);
            return std::nullopt;
        }
        if (res.bytes > kBombRatioFloor &&
            (entry.packed == 0 || res.bytes / entry.packed > kMaxBombRatio)) {
            rejected_bomb = true;
            ::close(memfd);
            return std::nullopt;
        }
        unpacked_so_far += res.bytes;
        std::string out(static_cast<std::size_t>(res.bytes), '\0');
        std::size_t got = 0;
        while (got < out.size()) {
            const ssize_t n =
                ::pread(memfd, out.data() + got, out.size() - got, static_cast<off_t>(got));
            if (n < 0 && errno == EINTR) {
                continue;
            }
            if (n <= 0) {
                ::close(memfd);
                return std::nullopt;
            }
            got += static_cast<std::size_t>(n);
        }
        ::close(memfd);
        return out;
    }

    [[nodiscard]] std::optional<std::string> read_path(std::string_view path) {
        const nordend::archive::Entry* const entry = find(path);
        return entry != nullptr ? read_entry(*entry) : std::nullopt;
    }
};

std::string normalize_zip_path(std::string_view base_dir, std::string_view href) {
    // Strip fragment or query.
    if (const std::size_t q = href.find_first_of("#?"); q != std::string_view::npos) {
        href = href.substr(0, q);
    }
    if (href.empty() || href.front() == '/' || href.find(':') != std::string_view::npos) {
        return {};
    }
    // Decode percent-escapes like %20.
    std::string decoded;
    decoded.reserve(base_dir.size() + 1 + href.size());
    if (!base_dir.empty()) {
        decoded.append(base_dir);
        if (decoded.back() != '/') {
            decoded.push_back('/');
        }
    }
    for (std::size_t i = 0; i < href.size(); ++i) {
        if (href[i] == '%' && i + 2 < href.size()) {
            auto hex = [](char c) -> int {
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
            };
            const int hi = hex(href[i + 1]);
            const int lo = hex(href[i + 2]);
            if (hi >= 0 && lo >= 0) {
                const auto byte = static_cast<unsigned char>((static_cast<unsigned>(hi) << 4U) |
                                                             static_cast<unsigned>(lo));
                if (byte == 0) {
                    return {};
                }
                decoded.push_back(static_cast<char>(byte));
                i += 2;
                continue;
            }
        }
        decoded.push_back(href[i]);
    }
    std::vector<std::string_view> parts;
    std::size_t pos = 0;
    while (pos <= decoded.size()) {
        const std::size_t slash = decoded.find('/', pos);
        const std::string_view part = slash == std::string_view::npos
                                          ? std::string_view{decoded}.substr(pos)
                                          : std::string_view{decoded}.substr(pos, slash - pos);
        if (part == "..") {
            if (parts.empty()) {
                return {};  // traversal outside archive root
            }
            parts.pop_back();
        } else if (!part.empty() && part != ".") {
            parts.push_back(part);
        }
        if (slash == std::string_view::npos) {
            break;
        }
        pos = slash + 1;
    }
    std::string out;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        if (i > 0) {
            out.push_back('/');
        }
        out.append(parts[i]);
    }
    return out;
}

std::size_t parse_uint(std::string_view s, std::size_t fallback = 0) noexcept {
    std::size_t val = 0;
    const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), val);
    return ec == std::errc{} && ptr == s.data() + s.size() ? val : fallback;
}

// Parses numbered archive members like "ppt/slides/slide12.xml" -> 12.
std::optional<std::size_t> numbered_member(std::string_view path, std::string_view prefix,
                                           std::string_view suffix) noexcept {
    if (!path.starts_with(prefix) || !path.ends_with(suffix) ||
        path.size() <= prefix.size() + suffix.size()) {
        return std::nullopt;
    }
    const std::string_view num =
        path.substr(prefix.size(), path.size() - prefix.size() - suffix.size());
    std::size_t value = 0;
    const auto [ptr, ec] = std::from_chars(num.data(), num.data() + num.size(), value);
    if (ec != std::errc{} || ptr != num.data() + num.size()) {
        return std::nullopt;
    }
    return value;
}

// A member's own number when it is in [1, kMaxHeadingNumber], else its 1-based place in the
// order of the members.
std::uint32_t heading_number(std::size_t member, std::size_t place) noexcept {
    return static_cast<std::uint32_t>(
        member >= 1 && member <= nordend::text::kMaxHeadingNumber ? member : place + 1);
}

// Parses Excel column letters from a cell reference like "AB12" -> 27 (0-based).
// Returns nullopt when no column letters are present, and kMaxTableCols when beyond the limit.
std::optional<std::size_t> excel_column(std::string_view ref) noexcept {
    std::size_t col = 0;
    std::size_t letters = 0;
    for (const char c : ref) {
        if (c >= 'A' && c <= 'Z') {
            col = (col * 26) + static_cast<std::size_t>(c - 'A' + 1);
            ++letters;
            if (col > kMaxTableCols) {
                return kMaxTableCols;
            }
        } else if (c >= 'a' && c <= 'z') {
            col = (col * 26) + static_cast<std::size_t>(c - 'a' + 1);
            ++letters;
            if (col > kMaxTableCols) {
                return kMaxTableCols;
            }
        } else {
            break;
        }
    }
    if (letters == 0 || col == 0) {
        return std::nullopt;
    }
    return col - 1;
}

struct Metadata {
    std::string title;
    std::string creator;
};

Metadata read_metadata(std::string_view xml_text) {
    struct MetaVisitor final : xml::Visitor {
        Metadata meta;
        std::string_view active;

        bool on_start(std::string_view name,
                      const std::vector<xml::Attribute>& /*attrs*/) override {
            const std::string_view local = xml::local_name(name);
            if (local == "title" || local == "creator") {
                active = local;
            }
            return true;
        }

        bool on_end(std::string_view name) override {
            if (xml::local_name(name) == active) {
                active = {};
            }
            return true;
        }

        bool on_text(std::string_view text) override {
            if (active == "title") {
                append_capped(meta.title, text, 512);
            } else if (active == "creator") {
                append_capped(meta.creator, text, 512);
            }
            return true;
        }
    } visitor;

    xml::parse(xml_text, visitor);
    return visitor.meta;
}

void emit_metadata_header(const Metadata& meta, TextBuilder& builder) {
    if (!meta.title.empty()) {
        builder.add_heading(meta.title);
    }
    if (!meta.creator.empty()) {
        builder.add_paragraph(meta.creator);
    }
    if (!meta.title.empty() || !meta.creator.empty()) {
        builder.add_blank();
    }
}

// ---------------------------------------------------------------------------
// ODT / ODP
// ---------------------------------------------------------------------------

void extract_odt_or_odp(std::string_view content_xml, bool presentation, TextBuilder& builder) {
    struct Para {
        bool heading{false};
        std::string text;
    };

    struct Visitor final : xml::Visitor {
        TextBuilder& out;
        bool odp{false};
        bool in_body{false};
        std::uint32_t slide_index{0};
        std::vector<Para> para_stack;
        std::vector<std::string> deferred;

        Visitor(TextBuilder& b, bool p) : out{b}, odp{p} {}

        bool on_start(std::string_view name, const std::vector<xml::Attribute>& attrs) override {
            const std::string_view local = xml::local_name(name);
            if (local == "body") {
                in_body = true;
            } else if (in_body && odp && local == "page") {
                if (slide_index >= kMaxSlides) {
                    out.mark_truncated();
                    return false;
                }
                ++slide_index;
                const std::string_view page_name = xml::attr_value(attrs, "name");
                const bool ok = page_name.empty()
                                    ? out.add_placeholder_heading(nordend::text::HeadingKind::slide,
                                                                  slide_index)
                                    : out.add_heading(page_name);
                if (!ok) {
                    return false;
                }
            } else if (in_body && (local == "p" || local == "h")) {
                para_stack.push_back({.heading = (local == "h"), .text = {}});
            } else if (!para_stack.empty() && local == "s") {
                std::string& cur = para_stack.back().text;
                if (cur.size() < kMaxParaBytes) {
                    const auto count =
                        std::min<std::size_t>({parse_uint(xml::attr_value(attrs, "c"), 1),
                                               std::size_t{64}, kMaxParaBytes - cur.size()});
                    cur.append(count, ' ');
                }
            } else if (!para_stack.empty() && local == "tab") {
                std::string& cur = para_stack.back().text;
                if (cur.size() < kMaxParaBytes) {
                    cur.push_back(' ');
                }
            } else if (!para_stack.empty() && local == "line-break" &&
                       !para_stack.back().text.empty()) {
                if (para_stack.size() == 1) {
                    if (!out.add_paragraph(para_stack.back().text)) {
                        return false;
                    }
                } else if (deferred.size() < kMaxDeferred) {
                    deferred.push_back(std::move(para_stack.back().text));
                }
                para_stack.back().text.clear();
            }
            return !out.full();
        }

        bool on_end(std::string_view name) override {
            const std::string_view local = xml::local_name(name);
            if (local == "body") {
                in_body = false;
            } else if (!para_stack.empty() && (local == "p" || local == "h")) {
                Para finished = std::move(para_stack.back());
                para_stack.pop_back();
                if (!para_stack.empty()) {
                    if (!finished.text.empty() && deferred.size() < kMaxDeferred) {
                        deferred.push_back(std::move(finished.text));
                    }
                    return !out.full();
                }
                bool ok = finished.heading ? out.add_heading(finished.text)
                                           : out.add_paragraph(finished.text);
                for (const std::string& note : deferred) {
                    if (!ok) {
                        break;
                    }
                    ok = out.add_paragraph(note);
                }
                deferred.clear();
                return ok;
            }
            return !out.full();
        }

        bool on_text(std::string_view text) override {
            if (!para_stack.empty()) {
                append_capped(para_stack.back().text, text, kMaxParaBytes);
            }
            return true;
        }
    } visitor{builder, presentation};

    xml::parse(content_xml, visitor);
}

// ---------------------------------------------------------------------------
// ODS
// ---------------------------------------------------------------------------

void extract_ods(std::string_view content_xml, std::size_t row_limit, TextBuilder& builder) {
    struct Visitor final : xml::Visitor {
        TextBuilder& out;
        std::size_t max_rows{kMaxTableRows};
        std::size_t sheet_count{0};
        bool in_sheet{false};
        bool sheet_full{false};
        bool in_row{false};
        bool in_cell{false};
        bool in_para{false};
        std::size_t row_repeat{1};
        std::size_t col_repeat{1};
        std::size_t pending_empty{0};
        std::vector<std::vector<std::string>> rows;
        std::vector<std::string> current_row;
        std::string cell_text;

        Visitor(TextBuilder& b, std::size_t limit) : out{b}, max_rows{limit} {}

        bool on_start(std::string_view name, const std::vector<xml::Attribute>& attrs) override {
            const std::string_view local = xml::local_name(name);
            if (local == "table" && !in_sheet) {
                if (sheet_count >= kMaxSheets) {
                    out.mark_truncated();
                    return false;
                }
                ++sheet_count;
                in_sheet = true;
                sheet_full = false;
                rows.clear();
                const std::string_view sheet_name = xml::attr_value(attrs, "name");
                const bool ok = sheet_name.empty() ? out.add_placeholder_heading(
                                                         nordend::text::HeadingKind::sheet,
                                                         static_cast<std::uint32_t>(sheet_count))
                                                   : out.add_heading(sheet_name);
                if (!ok) {
                    return false;
                }
            } else if (in_sheet && !sheet_full && local == "table-row") {
                in_row = true;
                current_row.clear();
                pending_empty = 0;
                row_repeat = parse_uint(xml::attr_value(attrs, "number-rows-repeated"), 1);
            } else if (in_row && (local == "table-cell" || local == "covered-table-cell")) {
                in_cell = true;
                cell_text.clear();
                col_repeat = parse_uint(xml::attr_value(attrs, "number-columns-repeated"), 1);
            } else if (in_cell && local == "p") {
                if (!cell_text.empty() && cell_text.size() < kMaxCellBytes) {
                    cell_text.push_back(' ');
                }
                in_para = true;
            }
            return !out.full();
        }

        bool on_end(std::string_view name) override {
            const std::string_view local = xml::local_name(name);
            if (local == "p" && in_para) {
                in_para = false;
            } else if (in_cell && (local == "table-cell" || local == "covered-table-cell")) {
                in_cell = false;
                if (cell_text.empty()) {
                    const std::size_t used =
                        std::min(kMaxTableCols, current_row.size() + pending_empty);
                    pending_empty += std::min(col_repeat, kMaxTableCols - used);
                } else {
                    if (pending_empty > 0) {
                        const std::size_t room_empty = current_row.size() < kMaxTableCols
                                                           ? kMaxTableCols - current_row.size()
                                                           : 0;
                        current_row.resize(current_row.size() +
                                           std::min(pending_empty, room_empty));
                        pending_empty = 0;
                    }
                    const std::size_t room =
                        current_row.size() < kMaxTableCols ? kMaxTableCols - current_row.size() : 0;
                    const std::size_t copies = std::min(col_repeat, room);
                    if (col_repeat > room) {
                        out.mark_truncated();
                    }
                    current_row.reserve(current_row.size() + copies);
                    for (std::size_t k = 0; k < copies; ++k) {
                        current_row.push_back(cell_text);
                    }
                }
                cell_text.clear();
            } else if (in_row && local == "table-row") {
                in_row = false;
                pending_empty = 0;
                while (!current_row.empty() && current_row.back().empty()) {
                    current_row.pop_back();
                }
                if (!current_row.empty()) {
                    const std::size_t room = rows.size() < max_rows ? max_rows - rows.size() : 0;
                    const std::size_t copies = std::min(row_repeat, room);
                    if (row_repeat > room) {
                        out.mark_truncated();
                        sheet_full = true;
                    }
                    rows.reserve(rows.size() + copies);
                    for (std::size_t k = 0; k < copies; ++k) {
                        rows.push_back(current_row);
                    }
                    if (rows.size() >= max_rows) {
                        sheet_full = true;
                    }
                }
                current_row.clear();
            } else if (in_sheet && local == "table") {
                in_sheet = false;
                sheet_full = false;
                if (!out.add_table(rows, true)) {
                    return false;
                }
                rows.clear();
            }
            return !out.full();
        }

        bool on_text(std::string_view text) override {
            if (in_para) {
                append_capped(cell_text, text, kMaxCellBytes);
            }
            return true;
        }
    } visitor{builder, row_limit};

    xml::parse(content_xml, visitor);
}

// ---------------------------------------------------------------------------
// DOCX
// ---------------------------------------------------------------------------

void extract_docx(std::string_view doc_xml, TextBuilder& builder) {
    struct Para {
        bool heading{false};
        std::string text;
    };

    struct Visitor final : xml::Visitor {
        TextBuilder& out;
        std::size_t skip_depth{0};
        std::size_t text_depth{0};
        std::vector<Para> para_stack;
        std::vector<std::string> deferred;

        explicit Visitor(TextBuilder& b) : out{b} {}

        bool on_start(std::string_view name, const std::vector<xml::Attribute>& attrs) override {
            const std::string_view local = xml::local_name(name);
            if (local == "Fallback") {
                ++skip_depth;
                return true;
            }
            if (skip_depth > 0) {
                return true;
            }
            if (local == "p") {
                para_stack.push_back({.heading = false, .text = {}});
            } else if (!para_stack.empty() && local == "pStyle") {
                const std::string_view val = xml::attr_value(attrs, "val");
                if (val.starts_with("Heading") || val.starts_with("heading") || val == "Title") {
                    para_stack.back().heading = true;
                }
            } else if (!para_stack.empty() && local == "t") {
                ++text_depth;
            } else if (!para_stack.empty() && local == "tab") {
                if (para_stack.back().text.size() < kMaxParaBytes) {
                    para_stack.back().text.push_back(' ');
                }
            } else if (!para_stack.empty() && (local == "br" || local == "cr") &&
                       !para_stack.back().text.empty()) {
                if (para_stack.size() == 1) {
                    if (!out.add_paragraph(para_stack.back().text)) {
                        return false;
                    }
                } else if (deferred.size() < kMaxDeferred) {
                    deferred.push_back(std::move(para_stack.back().text));
                }
                para_stack.back().text.clear();
            }
            return !out.full();
        }

        bool on_end(std::string_view name) override {
            const std::string_view local = xml::local_name(name);
            if (local == "Fallback" && skip_depth > 0) {
                --skip_depth;
                return true;
            }
            if (skip_depth > 0) {
                return true;
            }
            if (local == "t" && text_depth > 0) {
                --text_depth;
            } else if (local == "p" && !para_stack.empty()) {
                Para finished = std::move(para_stack.back());
                para_stack.pop_back();
                if (!para_stack.empty()) {
                    if (!finished.text.empty() && deferred.size() < kMaxDeferred) {
                        deferred.push_back(std::move(finished.text));
                    }
                    return !out.full();
                }
                bool ok = finished.heading ? out.add_heading(finished.text)
                                           : out.add_paragraph(finished.text);
                for (const std::string& extra : deferred) {
                    if (!ok) {
                        break;
                    }
                    ok = out.add_paragraph(extra);
                }
                deferred.clear();
                return ok;
            }
            return !out.full();
        }

        bool on_text(std::string_view text) override {
            if (skip_depth == 0 && text_depth > 0 && !para_stack.empty()) {
                append_capped(para_stack.back().text, text, kMaxParaBytes);
            }
            return true;
        }
    } visitor{builder};

    xml::parse(doc_xml, visitor);
}

// ---------------------------------------------------------------------------
// XLSX
// ---------------------------------------------------------------------------

std::vector<std::string> parse_shared_strings(std::string_view ss_xml) {
    struct Visitor final : xml::Visitor {
        std::vector<std::string> strings;
        bool in_si{false};
        bool in_t{false};
        std::string current;

        bool on_start(std::string_view name,
                      const std::vector<xml::Attribute>& /*attrs*/) override {
            const std::string_view local = xml::local_name(name);
            if (local == "si") {
                if (strings.size() >= kMaxSharedStrings) {
                    return false;
                }
                in_si = true;
                current.clear();
            } else if (in_si && local == "t") {
                in_t = true;
            }
            return true;
        }

        bool on_end(std::string_view name) override {
            const std::string_view local = xml::local_name(name);
            if (local == "t") {
                in_t = false;
            } else if (local == "si" && in_si) {
                in_si = false;
                strings.push_back(std::move(current));
                current.clear();
            }
            return true;
        }

        bool on_text(std::string_view text) override {
            if (in_t) {
                append_capped(current, text, kMaxCellBytes);
            }
            return true;
        }
    } visitor;

    xml::parse(ss_xml, visitor);
    return visitor.strings;
}

struct WorkbookSheet {
    std::string name;
    std::string rel_id;
};

std::vector<WorkbookSheet> parse_workbook_sheets(std::string_view wb_xml) {
    struct Visitor final : xml::Visitor {
        std::vector<WorkbookSheet> sheets;

        bool on_start(std::string_view name, const std::vector<xml::Attribute>& attrs) override {
            if (xml::local_name(name) == "sheet" && sheets.size() < kMaxSheets * 4) {
                sheets.push_back({.name = std::string{xml::attr_value(attrs, "name")},
                                  .rel_id = std::string{xml::attr_value(attrs, "r:id")}});
            }
            return true;
        }

        bool on_end(std::string_view /*name*/) override { return true; }

        bool on_text(std::string_view /*text*/) override { return true; }
    } visitor;

    xml::parse(wb_xml, visitor);
    return visitor.sheets;
}

std::unordered_map<std::string, std::string> parse_workbook_rels(std::string_view rels_xml) {
    struct Visitor final : xml::Visitor {
        std::unordered_map<std::string, std::string> targets;

        bool on_start(std::string_view name, const std::vector<xml::Attribute>& attrs) override {
            if (xml::local_name(name) != "Relationship" || targets.size() >= kMaxZipEntries) {
                return true;
            }
            if (xml::attr_value(attrs, "TargetMode") == "External") {
                return true;
            }
            const std::string_view id = xml::attr_value(attrs, "Id");
            const std::string_view target = xml::attr_value(attrs, "Target");
            const std::string_view type = xml::attr_value(attrs, "Type");
            if (id.empty() || target.empty()) {
                return true;
            }
            if (!type.empty() && !type.ends_with("/worksheet")) {
                return true;
            }
            std::string path;
            if (target.front() == '/') {
                path = normalize_zip_path({}, target.substr(1));
            } else {
                path = normalize_zip_path("xl", target);
            }
            if (path.empty() || (type.empty() && path.starts_with("xl/chartsheets/"))) {
                return true;
            }
            targets.emplace(std::string{id}, std::move(path));
            return true;
        }

        bool on_end(std::string_view /*name*/) override { return true; }

        bool on_text(std::string_view /*text*/) override { return true; }
    } visitor;

    xml::parse(rels_xml, visitor);
    return visitor.targets;
}

void extract_xlsx_sheet(std::string_view sheet_xml, const std::vector<std::string>& shared,
                        std::size_t row_limit, TextBuilder& builder) {
    struct Visitor final : xml::Visitor {
        const std::vector<std::string>& strings;
        std::size_t max_rows{kMaxTableRows};
        std::vector<std::vector<std::string>> rows;
        std::vector<std::string> row;
        bool in_row{false};
        bool in_cell{false};
        bool in_val{false};
        bool in_inline_t{false};
        std::string cell_type;
        std::optional<std::size_t> cell_col;
        std::string raw_val;
        bool hit_limit{false};

        Visitor(const std::vector<std::string>& s, std::size_t limit)
            : strings{s}, max_rows{limit} {}

        bool on_start(std::string_view name, const std::vector<xml::Attribute>& attrs) override {
            const std::string_view local = xml::local_name(name);
            if (local == "row") {
                if (rows.size() >= max_rows) {
                    hit_limit = true;
                    return false;
                }
                in_row = true;
                row.clear();
            } else if (in_row && local == "c") {
                in_cell = true;
                cell_type = std::string{xml::attr_value(attrs, "t")};
                cell_col = excel_column(xml::attr_value(attrs, "r"));
                raw_val.clear();
            } else if (in_cell && local == "v") {
                in_val = true;
            } else if (in_cell && local == "t") {
                in_inline_t = true;
            }
            return true;
        }

        bool on_end(std::string_view name) override {
            const std::string_view local = xml::local_name(name);
            if (local == "v") {
                in_val = false;
            } else if (local == "t") {
                in_inline_t = false;
            } else if (local == "c" && in_cell) {
                in_cell = false;
                std::string value;
                if (cell_type == "s") {
                    const std::size_t idx = parse_uint(raw_val, strings.size());
                    if (idx < strings.size()) {
                        value = strings[idx];
                    }
                } else if (cell_type == "b") {
                    value = raw_val == "1" ? "TRUE" : "FALSE";
                } else {
                    value = std::move(raw_val);
                }
                const std::size_t col = cell_col.value_or(row.size());
                if (col < kMaxTableCols) {
                    if (row.size() <= col) {
                        row.resize(col + 1);
                    }
                    row[col] = std::move(value);
                } else {
                    hit_limit = true;
                }
                raw_val.clear();
            } else if (local == "row" && in_row) {
                in_row = false;
                while (!row.empty() && row.back().empty()) {
                    row.pop_back();
                }
                if (!row.empty()) {
                    rows.push_back(std::move(row));
                }
                row.clear();
            }
            return true;
        }

        bool on_text(std::string_view text) override {
            if (in_val || in_inline_t) {
                append_capped(raw_val, text, kMaxCellBytes);
            }
            return true;
        }
    } visitor{shared, row_limit};

    xml::parse(sheet_xml, visitor);
    if (visitor.hit_limit) {
        builder.mark_truncated();
    }
    builder.add_table(visitor.rows, true);
}

// ---------------------------------------------------------------------------
// PPTX
// ---------------------------------------------------------------------------

void extract_pptx_slide(std::string_view slide_xml, TextBuilder& builder) {
    struct Visitor final : xml::Visitor {
        TextBuilder& out;
        bool in_para{false};
        bool in_t{false};
        std::string para;

        explicit Visitor(TextBuilder& b) : out{b} {}

        bool on_start(std::string_view name,
                      const std::vector<xml::Attribute>& /*attrs*/) override {
            const std::string_view local = xml::local_name(name);
            if (local == "p") {
                in_para = true;
                para.clear();
            } else if (in_para && local == "t") {
                in_t = true;
            } else if (in_para && local == "br" && !para.empty()) {
                if (!out.add_paragraph(para)) {
                    return false;
                }
                para.clear();
            }
            return !out.full();
        }

        bool on_end(std::string_view name) override {
            const std::string_view local = xml::local_name(name);
            if (local == "t") {
                in_t = false;
            } else if (local == "p" && in_para) {
                in_para = false;
                const bool ok = out.add_paragraph(para);
                para.clear();
                return ok;
            }
            return !out.full();
        }

        bool on_text(std::string_view text) override {
            if (in_t) {
                append_capped(para, text, 65'536);
            }
            return true;
        }
    } visitor{builder};

    xml::parse(slide_xml, visitor);
}

// ---------------------------------------------------------------------------
// EPUB
// ---------------------------------------------------------------------------

std::string find_epub_opf(std::string_view container_xml) {
    struct Visitor final : xml::Visitor {
        std::string opf;

        bool on_start(std::string_view name, const std::vector<xml::Attribute>& attrs) override {
            if (xml::local_name(name) == "rootfile" && opf.empty()) {
                opf = std::string{xml::attr_value(attrs, "full-path")};
                return false;
            }
            return true;
        }

        bool on_end(std::string_view /*name*/) override { return true; }

        bool on_text(std::string_view /*text*/) override { return true; }
    } visitor;

    xml::parse(container_xml, visitor);
    return visitor.opf;
}

struct EpubPackage {
    Metadata meta;
    std::vector<std::string> chapter_paths;
};

EpubPackage parse_epub_opf(std::string_view opf_xml, std::string_view opf_path) {
    struct Visitor final : xml::Visitor {
        Metadata meta;
        std::string_view meta_tag;
        std::unordered_map<std::string, std::string> manifest;
        std::vector<std::string> spine;

        bool on_start(std::string_view name, const std::vector<xml::Attribute>& attrs) override {
            const std::string_view local = xml::local_name(name);
            if (local == "title" || local == "creator") {
                meta_tag = local;
            } else if (local == "item") {
                const std::string_view id = xml::attr_value(attrs, "id");
                const std::string_view href = xml::attr_value(attrs, "href");
                if (!id.empty() && !href.empty() && manifest.size() < 4096) {
                    manifest.emplace(std::string{id}, std::string{href});
                }
            } else if (local == "itemref" && spine.size() < kMaxChapters) {
                const std::string_view idref = xml::attr_value(attrs, "idref");
                if (!idref.empty()) {
                    spine.emplace_back(idref);
                }
            }
            return true;
        }

        bool on_end(std::string_view name) override {
            if (xml::local_name(name) == meta_tag) {
                meta_tag = {};
            }
            return true;
        }

        bool on_text(std::string_view text) override {
            if (meta_tag == "title") {
                append_capped(meta.title, text, 512);
            } else if (meta_tag == "creator") {
                append_capped(meta.creator, text, 512);
            }
            return true;
        }
    } visitor;

    xml::parse(opf_xml, visitor);

    std::string_view base_dir;
    if (const std::size_t slash = opf_path.rfind('/'); slash != std::string_view::npos) {
        base_dir = opf_path.substr(0, slash);
    }
    EpubPackage pkg;
    pkg.meta = std::move(visitor.meta);
    pkg.chapter_paths.reserve(visitor.spine.size());
    for (const std::string& idref : visitor.spine) {
        if (const auto it = visitor.manifest.find(idref); it != visitor.manifest.end()) {
            std::string resolved = normalize_zip_path(base_dir, it->second);
            if (!resolved.empty()) {
                pkg.chapter_paths.push_back(std::move(resolved));
            }
        }
    }
    return pkg;
}

void extract_xhtml(std::string_view xhtml, TextBuilder& builder) {
    struct Visitor final : xml::Visitor {
        TextBuilder& out;
        int skip_depth{0};
        bool heading{false};
        std::string block;

        explicit Visitor(TextBuilder& b) : out{b} {}

        static bool is_heading(std::string_view tag) noexcept {
            return tag.size() == 2 && (tag[0] == 'h' || tag[0] == 'H') && tag[1] >= '1' &&
                   tag[1] <= '6';
        }

        static bool is_skip_tag(std::string_view tag) noexcept {
            return tag == "head" || tag == "style" || tag == "script" || tag == "title" ||
                   tag == "svg";
        }

        static bool is_block_tag(std::string_view tag) noexcept {
            return tag == "p" || tag == "div" || tag == "li" || tag == "blockquote" ||
                   tag == "pre" || tag == "tr" || tag == "dt" || tag == "dd" || tag == "section" ||
                   tag == "article";
        }

        bool flush() {
            if (block.empty()) {
                return !out.full();
            }
            const bool ok = heading ? out.add_heading(block) : out.add_paragraph(block);
            block.clear();
            heading = false;
            return ok;
        }

        bool on_start(std::string_view name,
                      const std::vector<xml::Attribute>& /*attrs*/) override {
            const std::string_view local = xml::local_name(name);
            if (is_skip_tag(local)) {
                ++skip_depth;
                return true;
            }
            if (skip_depth > 0) {
                return true;
            }
            if (local == "br") {
                return flush();
            }
            if (is_heading(local)) {
                if (!flush()) {
                    return false;
                }
                heading = true;
            } else if (is_block_tag(local) && !flush()) {
                return false;
            }
            return !out.full();
        }

        bool on_end(std::string_view name) override {
            const std::string_view local = xml::local_name(name);
            if (is_skip_tag(local) && skip_depth > 0) {
                --skip_depth;
                return true;
            }
            if (skip_depth > 0) {
                return true;
            }
            if (is_heading(local) || is_block_tag(local)) {
                return flush();
            }
            return !out.full();
        }

        bool on_text(std::string_view text) override {
            if (skip_depth > 0) {
                return true;
            }
            // Collapse runs of HTML whitespace to single spaces.
            for (const char c : text) {
                if (block.size() >= 65'536) {
                    break;
                }
                if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                    if (!block.empty() && block.back() != ' ') {
                        block.push_back(' ');
                    }
                } else {
                    block.push_back(c);
                }
            }
            return true;
        }
    } visitor{builder};

    xml::parse(xhtml, visitor);
    if (!builder.full()) {
        visitor.flush();
    }
}

}  // namespace

nordend::text::Loaded read_zip_document(int fd, std::string_view kind,
                                        const nordend::text::Limits& limits) {
    nordend::archive::Listing listing = nordend::formats::archive::list(
        fd, {.max_entries = kMaxZipEntries, .max_path_bytes = kMaxZipPathBytes});
    if (listing.format != nordend::archive::Format::zip || listing.entries.empty()) {
        return {.failure = nordend::text::Failure::unreadable,
                .detail = listing.detail.empty() ? core::translatable("the file could not be read")
                                                 : listing.detail,
                .text = {}};
    }
    ZipReader zip;
    zip.fd = fd;
    zip.entries = std::move(listing.entries);

    std::string label;
    if (kind == "odt") {
        label = "ODT";
    } else if (kind == "ods") {
        label = "ODS";
    } else if (kind == "odp") {
        label = "ODP";
    } else if (kind == "docx") {
        label = "DOCX";
    } else if (kind == "xlsx") {
        label = "XLSX";
    } else if (kind == "pptx") {
        label = "PPTX";
    } else if (kind == "epub") {
        label = "EPUB";
    }

    TextBuilder builder{limits, std::move(label)};
    const std::size_t row_limit = limits.max_lines > 0
                                      ? std::min<std::size_t>(kMaxTableRows, limits.max_lines)
                                      : kMaxTableRows;
    bool found_content = false;

    if (kind == "odt" || kind == "ods" || kind == "odp") {
        if (const std::optional<std::string> meta_xml = zip.read_path("meta.xml")) {
            emit_metadata_header(read_metadata(*meta_xml), builder);
        }
        if (const std::optional<std::string> content_xml = zip.read_path("content.xml")) {
            found_content = true;
            if (kind == "ods") {
                extract_ods(*content_xml, row_limit, builder);
            } else {
                extract_odt_or_odp(*content_xml, kind == "odp", builder);
            }
        }
    } else if (kind == "docx") {
        if (const std::optional<std::string> core_xml = zip.read_path("docProps/core.xml")) {
            emit_metadata_header(read_metadata(*core_xml), builder);
        }
        if (const std::optional<std::string> doc_xml = zip.read_path("word/document.xml")) {
            found_content = true;
            extract_docx(*doc_xml, builder);
        }
    } else if (kind == "xlsx") {
        std::vector<std::string> shared;
        if (const std::optional<std::string> ss_xml = zip.read_path("xl/sharedStrings.xml")) {
            shared = parse_shared_strings(*ss_xml);
        }
        std::vector<WorkbookSheet> wb_sheets;
        if (const std::optional<std::string> wb_xml = zip.read_path("xl/workbook.xml")) {
            wb_sheets = parse_workbook_sheets(*wb_xml);
        }
        std::unordered_map<std::string, std::string> rels;
        if (const std::optional<std::string> rels_xml =
                zip.read_path("xl/_rels/workbook.xml.rels")) {
            rels = parse_workbook_rels(*rels_xml);
        }

        struct ResolvedSheet {
            std::string name;
            std::uint32_t fallback_number{0};
            const nordend::archive::Entry* entry{nullptr};
        };

        std::vector<ResolvedSheet> resolved;
        if (!wb_sheets.empty() && !rels.empty()) {
            for (const WorkbookSheet& sheet : wb_sheets) {
                const auto it = rels.find(sheet.rel_id);
                if (it == rels.end()) {
                    continue;
                }
                const nordend::archive::Entry* const entry = zip.find(it->second);
                if (entry == nullptr) {
                    continue;
                }
                if (resolved.size() >= kMaxSheets) {
                    builder.mark_truncated();
                    break;
                }
                if (sheet.name.empty()) {
                    resolved.push_back(
                        {.name = {},
                         .fallback_number = static_cast<std::uint32_t>(resolved.size() + 1),
                         .entry = entry});
                } else {
                    resolved.push_back({.name = sheet.name, .fallback_number = 0, .entry = entry});
                }
            }
        }
        if (resolved.empty()) {
            std::vector<std::pair<std::size_t, const nordend::archive::Entry*>> sheets;
            for (const nordend::archive::Entry& entry : zip.entries) {
                if (const std::optional<std::size_t> n =
                        numbered_member(entry.path, "xl/worksheets/sheet", ".xml")) {
                    sheets.emplace_back(*n, &entry);
                }
            }
            std::ranges::sort(sheets,
                              [](const auto& a, const auto& b) { return a.first < b.first; });
            if (sheets.size() > kMaxSheets) {
                sheets.resize(kMaxSheets);
                builder.mark_truncated();
            }
            resolved.reserve(sheets.size());
            for (std::size_t i = 0; i < sheets.size(); ++i) {
                resolved.push_back({.name = {},
                                    .fallback_number = heading_number(sheets[i].first, i),
                                    .entry = sheets[i].second});
            }
        }
        for (const ResolvedSheet& sheet : resolved) {
            if (builder.full()) {
                break;
            }
            const std::optional<std::string> sheet_xml = zip.read_entry(*sheet.entry);
            if (!sheet_xml) {
                continue;
            }
            found_content = true;
            const bool ok = sheet.name.empty()
                                ? builder.add_placeholder_heading(nordend::text::HeadingKind::sheet,
                                                                  sheet.fallback_number)
                                : builder.add_heading(sheet.name);
            if (!ok) {
                break;
            }
            extract_xlsx_sheet(*sheet_xml, shared, row_limit, builder);
        }
    } else if (kind == "pptx") {
        if (const std::optional<std::string> core_xml = zip.read_path("docProps/core.xml")) {
            emit_metadata_header(read_metadata(*core_xml), builder);
        }
        std::vector<std::pair<std::size_t, const nordend::archive::Entry*>> slides;
        for (const nordend::archive::Entry& entry : zip.entries) {
            if (const std::optional<std::size_t> n =
                    numbered_member(entry.path, "ppt/slides/slide", ".xml")) {
                slides.emplace_back(*n, &entry);
            }
        }
        std::ranges::sort(slides, [](const auto& a, const auto& b) { return a.first < b.first; });
        if (slides.size() > kMaxSlides) {
            slides.resize(kMaxSlides);
            builder.mark_truncated();
        }
        for (std::size_t i = 0; i < slides.size(); ++i) {
            if (builder.full()) {
                break;
            }
            const std::optional<std::string> slide_xml = zip.read_entry(*slides[i].second);
            if (!slide_xml) {
                continue;
            }
            found_content = true;
            if (!builder.add_placeholder_heading(nordend::text::HeadingKind::slide,
                                                 heading_number(slides[i].first, i))) {
                break;
            }
            extract_pptx_slide(*slide_xml, builder);
        }
    } else if (kind == "epub") {
        if (const std::optional<std::string> container = zip.read_path("META-INF/container.xml")) {
            const std::string opf_path = normalize_zip_path({}, find_epub_opf(*container));
            if (!opf_path.empty()) {
                if (const std::optional<std::string> opf_xml = zip.read_path(opf_path)) {
                    const EpubPackage pkg = parse_epub_opf(*opf_xml, opf_path);
                    emit_metadata_header(pkg.meta, builder);
                    for (const std::string& chapter : pkg.chapter_paths) {
                        if (builder.full()) {
                            break;
                        }
                        if (const std::optional<std::string> xhtml = zip.read_path(chapter)) {
                            found_content = true;
                            extract_xhtml(*xhtml, builder);
                            builder.add_blank();
                        }
                    }
                }
            }
        }
    }

    if (!found_content) {
        return {.failure = nordend::text::Failure::unreadable,
                .detail = zip.rejected_bomb ? core::translatable("too large to read")
                                            : core::translatable("the file could not be read"),
                .text = {}};
    }
    if (zip.rejected_bomb) {
        builder.mark_truncated();
    }
    return {.failure = nordend::text::Failure::none, .detail = {}, .text = builder.finish()};
}

}  // namespace nordend::formats::document
