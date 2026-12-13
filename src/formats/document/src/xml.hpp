#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

// Restricted streaming XML parser for ODF, OOXML and EPUB inside nordend-preview:
// - iterative (no recursion) with a hard nesting limit (kMaxDepth);
// - ignores DOCTYPE/DTD declarations and never expands custom or external entities;
// - decodes only the 5 predefined XML entities (&amp;, &lt;, &gt;, &quot;, &apos;) and numeric
//   character references (&#...; / &#x...;);
// - stops immediately when any visitor callback returns false or an element limit is reached.
namespace nordend::formats::document::xml {

inline constexpr std::size_t kMaxDepth = 64;
inline constexpr std::size_t kMaxElements = 500'000;
inline constexpr std::size_t kMaxAttributes = 128;
inline constexpr std::size_t kMaxAttrBytes = std::size_t{64} * 1024;

struct Attribute {
    std::string_view name;
    std::string value;
};

struct Visitor {
    Visitor() = default;
    virtual ~Visitor() = default;
    Visitor(const Visitor&) = delete;
    Visitor& operator=(const Visitor&) = delete;
    Visitor(Visitor&&) = delete;
    Visitor& operator=(Visitor&&) = delete;

    // Return false from any callback to stop parsing immediately.
    virtual bool on_start(std::string_view name, const std::vector<Attribute>& attrs) = 0;
    virtual bool on_end(std::string_view name) = 0;
    virtual bool on_text(std::string_view text) = 0;
};

// Returns false on malformed input that prevents continuing or when a hard safety limit is hit;
// returning false from a visitor callback is a normal early stop and returns true.
bool parse(std::string_view input, Visitor& visitor);

// The local name after a namespace prefix ("w:p" -> "p", "p" -> "p").
[[nodiscard]] std::string_view local_name(std::string_view tag) noexcept;

// Looks up an attribute by exact name or local name; empty if not present.
[[nodiscard]] std::string_view attr_value(const std::vector<Attribute>& attrs,
                                          std::string_view name) noexcept;

// Decodes the 5 predefined XML entities and numeric references into UTF-8.
[[nodiscard]] std::string decode_entities(std::string_view text);

}  // namespace nordend::formats::document::xml
