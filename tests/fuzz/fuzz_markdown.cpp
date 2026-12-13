// Fuzzes the Markdown preview parser (0.16.5) and its IPC payload decoder: byte 0 chooses
// between parsing Markdown text (plus IPC round-trip) and feeding raw bytes directly into
// decode_markdown_payload as if from a compromised helper.
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "nordend/formats/text/markdown.hpp"
#include "nordend/formats/text/read.hpp"
#include "nordend/text/text.hpp"
#include "protocol.hpp"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    if (size == 0) {
        return 0;
    }
    const std::uint8_t mode = data[0];
    const std::span<const std::uint8_t> body{data + 1, size - 1};
    if ((mode & 1U) != 0U) {
        static_cast<void>(nordend::isolate::protocol::decode_markdown_payload(std::as_bytes(body)));
        return 0;
    }
    nordend::text::Limits limits;
    if ((mode & 2U) != 0U) {
        limits.max_bytes = 4096;
        limits.max_line_bytes = 256;
    }
    const nordend::text::Loaded decoded = nordend::formats::text::decode(body, false, limits);
    if (decoded.failure != nordend::text::Failure::none) {
        return 0;
    }
    const nordend::text::MarkdownDocument doc =
        nordend::formats::text::parse_markdown(decoded.text.lines);
    const std::vector<std::byte> encoded = nordend::isolate::protocol::encode_markdown_payload(doc);
    const std::optional<nordend::text::MarkdownDocument> back =
        nordend::isolate::protocol::decode_markdown_payload(encoded);
    if (!back) {
        __builtin_trap();
    }
    return 0;
}
