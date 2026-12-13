#pragma once

// The document family (0.16.5): CSV/TSV tables, RTF, ODF, OOXML and EPUB, read inside the
// isolated preview helper (nordend-preview), never in Nordend itself. Every parser enforces hard
// bounds on input size, nesting depth, zip expansion and output size.

#include <cstdint>
#include <string_view>

#include "nordend/text/text.hpp"

namespace nordend::formats::document {

enum class Format : std::uint8_t {
    none,
    csv,
    tsv,
    rtf,
    odt,
    ods,
    odp,
    docx,
    xlsx,
    pptx,
    epub,
};

// Which document format name and mime refer to; Format::none for ordinary text or unknown types.
[[nodiscard]] Format detect(std::string_view name, std::string_view mime) noexcept;

[[nodiscard]] bool handles(std::string_view name, std::string_view mime) noexcept;

// Extracts readable text or a formatted table from fd (kept open by the caller) within limits.
[[nodiscard]] nordend::text::Loaded read(int fd, std::string_view name, std::string_view mime,
                                         const nordend::text::Limits& limits);

[[nodiscard]] nordend::text::Loaded read_format(int fd, Format format,
                                                const nordend::text::Limits& limits);

// Reads request.path in this process (tests only; Nordend sends files to nordend-preview).
[[nodiscard]] nordend::text::Loaded load(const nordend::text::LoadRequest& request);

}  // namespace nordend::formats::document
