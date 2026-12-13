#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "output.hpp"

namespace nordend::formats::document {
namespace {

constexpr std::size_t kMaxCsvInput = std::size_t{512} * 1024;

// Chooses between ',' and ';' by counting unquoted separators in the first few lines.
char detect_delimiter(std::string_view text) noexcept {
    std::size_t commas = 0;
    std::size_t semicolons = 0;
    std::size_t lines = 0;
    bool in_quotes = false;
    for (std::size_t i = 0; i < text.size() && lines < 5; ++i) {
        const char c = text[i];
        if (c == '"') {
            if (in_quotes && i + 1 < text.size() && text[i + 1] == '"') {
                ++i;
            } else {
                in_quotes = !in_quotes;
            }
        } else if (!in_quotes) {
            if (c == ',') {
                ++commas;
            } else if (c == ';') {
                ++semicolons;
            } else if (c == '\n') {
                ++lines;
            }
        }
    }
    return semicolons > commas ? ';' : ',';
}

// RFC 4180 CSV/TSV parser bounded by max_rows and kMaxTableCols.
std::vector<std::vector<std::string>> parse_csv(std::string_view text, char delimiter,
                                                std::size_t max_rows, bool& truncated) {
    std::vector<std::vector<std::string>> rows;
    std::vector<std::string> row;
    std::string field;
    bool in_quotes = false;
    bool field_started = false;
    std::size_t i = 0;

    const auto finish_field = [&] {
        if (row.size() < kMaxTableCols) {
            row.push_back(std::move(field));
        } else {
            truncated = true;
        }
        field.clear();
        field_started = false;
    };

    const auto finish_row = [&] {
        finish_field();
        if (rows.size() < max_rows) {
            rows.push_back(std::move(row));
        } else {
            truncated = true;
        }
        row.clear();
    };

    while (i < text.size()) {
        if (rows.size() >= max_rows) {
            truncated = true;
            break;
        }
        const char c = text[i];
        if (in_quotes) {
            if (c == '"') {
                if (i + 1 < text.size() && text[i + 1] == '"') {
                    field.push_back('"');
                    i += 2;
                } else {
                    in_quotes = false;
                    ++i;
                }
            } else if (c == '\r' || c == '\n') {
                if (c == '\r' && i + 1 < text.size() && text[i + 1] == '\n') {
                    i += 2;
                } else {
                    ++i;
                }
                field.push_back(' ');
            } else {
                field.push_back(c);
                ++i;
            }
            continue;
        }
        if (c == '"' && !field_started) {
            in_quotes = true;
            field_started = true;
            ++i;
        } else if (c == delimiter) {
            finish_field();
            ++i;
        } else if (c == '\r' || c == '\n') {
            if (c == '\r' && i + 1 < text.size() && text[i + 1] == '\n') {
                i += 2;
            } else {
                ++i;
            }
            finish_row();
        } else {
            field.push_back(c);
            field_started = true;
            ++i;
        }
    }
    if (rows.size() < max_rows && (field_started || !row.empty())) {
        finish_row();
    }
    // Drop a trailing single empty row produced by a final blank line.
    while (!rows.empty() && rows.back().size() == 1 && rows.back()[0].empty()) {
        rows.pop_back();
    }
    return rows;
}

}  // namespace

nordend::text::Loaded read_csv(int fd, bool tsv, const nordend::text::Limits& limits) {
    const std::size_t doubled =
        limits.max_bytes >= kMaxCsvInput / 2 ? kMaxCsvInput : limits.max_bytes * 2;
    const std::size_t input_limit =
        std::min<std::size_t>(kMaxCsvInput, std::max<std::size_t>(doubled, 16'384));
    std::vector<std::uint8_t> raw;
    bool more = false;
    if (!read_prefix(fd, input_limit, raw, more)) {
        return {.failure = nordend::text::Failure::unreadable,
                .detail = std::error_code{errno, std::generic_category()}.message(),
                .text = {}};
    }
    std::string utf8;
    if (!bytes_to_utf8(raw, utf8)) {
        return {.failure = nordend::text::Failure::binary, .detail = {}, .text = {}};
    }
    // If truncated mid-file, drop the last possibly partial line unless it is the only one.
    if (more) {
        if (const std::size_t last_nl = utf8.rfind('\n'); last_nl != std::string::npos) {
            utf8.resize(last_nl);
        }
    }
    const char delimiter = tsv ? '\t' : detect_delimiter(utf8);
    const std::size_t row_limit = limits.max_lines > 0
                                      ? std::min<std::size_t>(kMaxTableRows, limits.max_lines)
                                      : kMaxTableRows;
    bool truncated = more;
    const std::vector<std::vector<std::string>> rows =
        parse_csv(utf8, delimiter, row_limit, truncated);

    TextBuilder builder{limits, tsv ? "TSV" : "CSV"};
    if (truncated) {
        builder.mark_truncated();
    }
    builder.add_table(rows, true);
    return {.failure = nordend::text::Failure::none, .detail = {}, .text = builder.finish()};
}

}  // namespace nordend::formats::document
