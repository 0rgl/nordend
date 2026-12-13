#pragma once

#include <filesystem>

#include "nordend/text/pdf_info.hpp"

// Own bounded PDF metadata reader (0.16.5): reads header, trailer/xref (including FlateDecode
// xref streams and object streams), /Info dictionary and /Root -> /Pages -> /Count inside the
// isolated preview helper (nordend-preview), never in Nordend itself.
namespace nordend::formats::document {

// Reads PDF metadata from fd (kept open by the caller) within hard bounds on reads, xref chains,
// nesting and decompression. Never throws; problems are returned in PdfInfo::problem.
[[nodiscard]] nordend::text::PdfInfo read_pdf_info(int fd);

// Opens path and reads its PDF metadata in this process (tests only).
[[nodiscard]] nordend::text::PdfInfo load_pdf_info(const std::filesystem::path& path);

}  // namespace nordend::formats::document
