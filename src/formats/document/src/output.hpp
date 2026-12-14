#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "nordend/text/text.hpp"

// Shared output builder for document previews. Enforces text::Limits strictly so every Text it
// produces passes isolate::protocol validation regardless of input size or tiny test limits.
namespace nordend::formats::document {

inline constexpr std::size_t kMaxTableRows = 500;
inline constexpr std::size_t kMaxTableCols = 64;
inline constexpr std::size_t kMaxColWidth = 36;
inline constexpr std::size_t kWrapColumns = 92;

// Reads up to max_bytes from fd starting at offset 0. Sets more = true if the file has more bytes.
// Returns false on I/O error.
[[nodiscard]] bool read_prefix(int fd, std::size_t max_bytes, std::vector<std::uint8_t>& out,
                               bool& more);

// Decodes UTF-8 (with optional BOM), UTF-16 LE/BE (with BOM) or CP1252 bytes to UTF-8.
// Returns false if a NUL byte/character is found (binary).
[[nodiscard]] bool bytes_to_utf8(std::span<const std::uint8_t> bytes, std::string& out);

// Appends a single CP1252 byte as UTF-8.
void append_cp1252(std::string& out, std::uint8_t byte);

// Appends a Unicode code point as UTF-8 (ignoring NUL, surrogates and out-of-range values).
void append_utf8(std::string& out, std::uint32_t cp);

// Strips invalid UTF-8 sequences and replaces control characters with spaces (newlines kept as
// spaces). Never leaves '\n', '\r' or '\0'.
[[nodiscard]] std::string sanitize_inline(std::string_view text);

// Counts approximate display columns (UTF-8 code points) of a sanitized UTF-8 string.
[[nodiscard]] std::size_t utf8_columns(std::string_view text) noexcept;

// Truncates UTF-8 text to at most max_cols code points, appending "..." or U+2026 if truncated.
[[nodiscard]] std::string fit_columns(std::string_view text, std::size_t max_cols);

class TextBuilder {
public:
    explicit TextBuilder(const nordend::text::Limits& limits, std::string language);

    [[nodiscard]] bool full() const noexcept { return full_; }

    void mark_truncated() noexcept { text_.truncated = true; }

    // Appends one raw line with optional non-overlapping sorted spans. Truncates line and spans
    // safely to limits.max_line_bytes. Returns false once limits are reached.
    bool add_line(std::string line, const std::vector<nordend::text::Span>& spans = {});

    // Appends a blank separator line unless the buffer is empty or already ends with a blank line.
    bool add_blank();

    // Appends a highlighted heading line with spacing above when not first.
    bool add_heading(std::string_view title);

    // Appends an empty placeholder line carrying a translatable heading kind + 1-based number.
    bool add_placeholder_heading(nordend::text::HeadingKind kind, std::uint32_t number);

    // Wraps and appends a paragraph on UTF-8 / word boundaries.
    bool add_paragraph(std::string_view paragraph);

    // Formats rows as an aligned monospace table (with header separator and numeric highlights).
    bool add_table(const std::vector<std::vector<std::string>>& rows, bool header_rule);

    [[nodiscard]] nordend::text::Text finish();

private:
    [[nodiscard]] bool has_heading_at(std::size_t line) const noexcept;

    nordend::text::Limits limits_;
    std::size_t line_limit_{0};
    std::size_t total_bytes_{0};
    bool full_{false};
    nordend::text::Text text_;
};

// Internal format readers implemented in separate translation units.
[[nodiscard]] nordend::text::Loaded read_csv(int fd, bool tsv, const nordend::text::Limits& limits);
[[nodiscard]] nordend::text::Loaded read_rtf(int fd, const nordend::text::Limits& limits);
[[nodiscard]] nordend::text::Loaded read_zip_document(int fd, std::string_view kind,
                                                      const nordend::text::Limits& limits);

}  // namespace nordend::formats::document
