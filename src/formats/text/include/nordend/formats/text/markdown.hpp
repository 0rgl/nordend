#pragma once

#include <span>
#include <string>

#include "nordend/text/text.hpp"

// Own bounded Markdown parser for Quick Look rendered previews (0.16.5). Linked only into the
// isolated preview helper (nordend-preview), tests and fuzzers, never into Nordend.
namespace nordend::formats::text {

// Parses UTF-8 lines (tabs already expanded, no '\n') into a flat block list within hard limits.
// Fenced code blocks are coloured with the existing syntax tables; images render as alt text only
// (never fetched from the network or read from disk).
[[nodiscard]] nordend::text::MarkdownDocument parse_markdown(std::span<const std::string> lines);

}  // namespace nordend::formats::text
