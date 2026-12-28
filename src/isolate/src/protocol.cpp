#include "protocol.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <unistd.h>
#include <utility>

namespace nordend::isolate::protocol {

void Packet::close_fds() {
    for (int& fd : fds) {
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
    }
}

namespace {

// musl's CMSG_NXTHDR compares a pointer difference with a size.
cmsghdr* next_header(msghdr* message, cmsghdr* header) {
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wsign-conversion"
    return CMSG_NXTHDR(message, header);
#pragma GCC diagnostic pop
}

}  // namespace

bool send_packet(int socket, std::span<const std::byte> bytes, std::span<const int> fds) {
    iovec part{.iov_base = const_cast<std::byte*>(bytes.data()),  // NOLINT: sendmsg's iovec
               .iov_len = bytes.size()};
    msghdr message{};
    message.msg_iov = &part;
    message.msg_iovlen = 1;
    alignas(cmsghdr) std::array<char, CMSG_SPACE(sizeof(int) * kMaxFds)> control{};
    if (!fds.empty()) {
        if (fds.size() > kMaxFds) {
            errno = EINVAL;
            return false;
        }
        message.msg_control = control.data();
        message.msg_controllen =
            static_cast<decltype(message.msg_controllen)>(CMSG_SPACE(sizeof(int) * fds.size()));
        cmsghdr* header = CMSG_FIRSTHDR(&message);
        header->cmsg_level = SOL_SOCKET;
        header->cmsg_type = SCM_RIGHTS;
        header->cmsg_len =
            static_cast<decltype(header->cmsg_len)>(CMSG_LEN(sizeof(int) * fds.size()));
        std::memcpy(CMSG_DATA(header), fds.data(), sizeof(int) * fds.size());
    }
    while (true) {
        const ssize_t sent = ::sendmsg(socket, &message, MSG_NOSIGNAL);
        if (sent < 0 && errno == EINTR) {
            continue;
        }
        return sent >= 0 && static_cast<std::size_t>(sent) == bytes.size();
    }
}

bool receive_packet(int socket, Packet& packet) {
    packet.fds.fill(-1);
    packet.length = 0;
    iovec part{.iov_base = packet.bytes.data(), .iov_len = packet.bytes.size()};
    msghdr message{};
    message.msg_iov = &part;
    message.msg_iovlen = 1;
    alignas(cmsghdr) std::array<char, CMSG_SPACE(sizeof(int) * (kMaxFds + 2))> control{};
    message.msg_control = control.data();
    message.msg_controllen = static_cast<decltype(message.msg_controllen)>(control.size());
    ssize_t got = ::recvmsg(socket, &message, MSG_CMSG_CLOEXEC);
    while (got < 0 && errno == EINTR) {
        got = ::recvmsg(socket, &message, MSG_CMSG_CLOEXEC);
    }
    // The descriptors first: they must be closed whatever else happens.
    for (cmsghdr* header = CMSG_FIRSTHDR(&message); header != nullptr;
         header = next_header(&message, header)) {
        if (header->cmsg_level != SOL_SOCKET || header->cmsg_type != SCM_RIGHTS) {
            continue;
        }
        const std::size_t count = (header->cmsg_len - CMSG_LEN(0)) / sizeof(int);
        for (std::size_t i = 0; i < count; ++i) {
            int fd = -1;
            std::memcpy(&fd, CMSG_DATA(header) + (i * sizeof(int)), sizeof(int));
            auto* const free_slot = std::ranges::find(packet.fds, -1);
            if (free_slot != packet.fds.end()) {
                *free_slot = fd;
            } else {
                ::close(fd);
            }
        }
    }
    if (got <= 0 || (message.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) != 0) {
        packet.close_fds();
        if (got == 0) {
            errno = 0;
        }
        return false;
    }
    packet.length = static_cast<std::size_t>(got);
    return true;
}

std::optional<Packet> receive_packet(int socket) {
    std::optional<Packet> packet{std::in_place};
    if (!receive_packet(socket, *packet)) {
        packet.reset();
    }
    return packet;
}

namespace {

// The text fields of a PhotoInfo, in the order they travel.
constexpr std::array kFields{
    &picture::PhotoInfo::camera,   &picture::PhotoInfo::lens,    &picture::PhotoInfo::exposure_time,
    &picture::PhotoInfo::aperture, &picture::PhotoInfo::iso,     &picture::PhotoInfo::focal_length,
    &picture::PhotoInfo::taken,    &picture::PhotoInfo::program, &picture::PhotoInfo::exposure_bias,
    &picture::PhotoInfo::metering, &picture::PhotoInfo::flash,   &picture::PhotoInfo::white_balance,
    &picture::PhotoInfo::software,
};

struct InfoHeader {
    std::uint32_t magic{kInfoMagic};
    std::uint32_t width{0};
    std::uint32_t height{0};
    std::int8_t rating{0};
    std::uint8_t has_rating{0};
    std::array<std::uint8_t, kFields.size()> lengths{};
};

}  // namespace

std::vector<std::byte> encode_info(const picture::PhotoInfo& info) {
    InfoHeader header;
    header.width = info.width;
    header.height = info.height;
    header.has_rating = info.rating ? 1 : 0;
    header.rating = static_cast<std::int8_t>(info.rating.value_or(0));
    std::vector<std::byte> out(sizeof(header));
    for (std::size_t i = 0; i < kFields.size(); ++i) {
        const std::string& text = info.*kFields.at(i);
        const std::size_t length = std::min(text.size(), kMaxField);
        header.lengths.at(i) = static_cast<std::uint8_t>(length);
        const auto* bytes = reinterpret_cast<const std::byte*>(text.data());  // NOLINT: bytes
        out.insert(out.end(), bytes, bytes + length);
    }
    std::memcpy(out.data(), &header, sizeof(header));
    return out;
}

std::optional<picture::PhotoInfo> decode_info(std::span<const std::byte> bytes) {
    InfoHeader header;
    if (bytes.size() < sizeof(header)) {
        return std::nullopt;
    }
    std::memcpy(&header, bytes.data(), sizeof(header));
    if (header.magic != kInfoMagic || header.has_rating > 1) {
        return std::nullopt;
    }
    std::size_t at = sizeof(header);
    picture::PhotoInfo info;
    info.width = header.width;
    info.height = header.height;
    if (header.has_rating == 1) {
        info.rating = header.rating;
    }
    for (std::size_t i = 0; i < kFields.size(); ++i) {
        const std::size_t length = header.lengths.at(i);
        if (bytes.size() - at < length) {
            return std::nullopt;
        }
        (info.*kFields.at(i))
            .assign(reinterpret_cast<const char*>(bytes.data() + at), length);  // NOLINT: bytes
        at += length;
    }
    if (at != bytes.size()) {
        return std::nullopt;
    }
    return info;
}

namespace {

constexpr std::array kPdfFields{
    &text::PdfInfo::version, &text::PdfInfo::title,    &text::PdfInfo::author,
    &text::PdfInfo::subject, &text::PdfInfo::creator,  &text::PdfInfo::producer,
    &text::PdfInfo::created, &text::PdfInfo::modified, &text::PdfInfo::problem,
};

struct PdfInfoHeader {
    std::uint32_t magic{kPdfInfoMagic};
    std::uint32_t pages{0};
    std::uint8_t has_pages{0};
    std::uint8_t encrypted{0};
    std::array<std::uint8_t, 2> reserved{};
    std::array<std::uint8_t, kPdfFields.size()> lengths{};
    std::array<std::uint8_t, 3> pad{};
};

static_assert(sizeof(PdfInfoHeader) == 24);

std::string_view cut_utf8_bytes(std::string_view text, std::size_t max_bytes) noexcept {
    if (text.size() <= max_bytes) {
        return text;
    }
    std::size_t end = max_bytes;
    while (end > 0 && (static_cast<unsigned char>(text[end]) & 0xC0U) == 0x80U) {
        --end;
    }
    return text.substr(0, end);
}

}  // namespace

std::vector<std::byte> encode_pdf_info(const text::PdfInfo& info) {
    PdfInfoHeader header;
    header.pages = info.has_pages ? info.pages : 0;
    header.has_pages = info.has_pages ? 1 : 0;
    header.encrypted = info.encrypted ? 1 : 0;
    std::vector<std::byte> out(sizeof(header));
    for (std::size_t i = 0; i < kPdfFields.size(); ++i) {
        const std::string_view field = cut_utf8_bytes(info.*kPdfFields.at(i), kMaxField);
        header.lengths.at(i) = static_cast<std::uint8_t>(field.size());
        if (!field.empty()) {
            const auto* bytes = reinterpret_cast<const std::byte*>(field.data());  // NOLINT: bytes
            out.insert(out.end(), bytes, bytes + field.size());
        }
    }
    std::memcpy(out.data(), &header, sizeof(header));
    return out;
}

std::optional<text::PdfInfo> decode_pdf_info(std::span<const std::byte> bytes) {
    PdfInfoHeader header;
    if (bytes.size() < sizeof(header)) {
        return std::nullopt;
    }
    std::memcpy(&header, bytes.data(), sizeof(header));
    if (header.magic != kPdfInfoMagic || header.has_pages > 1 || header.encrypted > 1 ||
        (header.has_pages == 0 && header.pages != 0) || header.reserved[0] != 0 ||
        header.reserved[1] != 0 || header.pad[0] != 0 || header.pad[1] != 0 || header.pad[2] != 0) {
        return std::nullopt;
    }
    std::size_t at = sizeof(header);
    text::PdfInfo info;
    info.has_pages = header.has_pages != 0;
    info.pages = header.pages;
    info.encrypted = header.encrypted != 0;
    for (std::size_t i = 0; i < kPdfFields.size(); ++i) {
        const std::size_t length = header.lengths.at(i);
        if (bytes.size() - at < length) {
            return std::nullopt;
        }
        const auto* chars = reinterpret_cast<const char*>(bytes.data() + at);  // NOLINT: bytes
        const std::string_view field{chars, length};
        const bool has_control = std::ranges::any_of(field, [](char ch) {
            const auto byte = static_cast<unsigned char>(ch);
            return byte < 0x20U || byte == 0x7FU;
        });
        if (has_control) {
            return std::nullopt;
        }
        (info.*kPdfFields.at(i)).assign(field);
        at += length;
    }
    if (at != bytes.size()) {
        return std::nullopt;
    }
    return info;
}

std::size_t text_payload_size(std::uint32_t bytes, std::uint32_t spans, std::uint32_t headings) {
    return ((std::size_t{bytes} + 3) / 4 * 4) + (std::size_t{spans} * 3 * sizeof(std::uint32_t)) +
           (std::size_t{headings} * 3 * sizeof(std::uint32_t));
}

std::vector<std::byte> encode_text_payload(const text::Text& text, std::uint32_t& bytes,
                                           std::uint32_t& spans, std::uint32_t& headings) {
    std::size_t text_bytes = 0;
    std::size_t span_count = 0;
    for (const std::string& line : text.lines) {
        text_bytes += line.size() + 1;
    }
    text_bytes -= text.lines.empty() ? std::size_t{0} : std::size_t{1};
    for (const std::vector<text::Span>& line : text.spans) {
        span_count += line.size();
    }
    bytes = static_cast<std::uint32_t>(text_bytes);
    spans = static_cast<std::uint32_t>(span_count);
    headings = static_cast<std::uint32_t>(text.headings.size());
    std::vector<std::byte> payload(text_payload_size(bytes, spans, headings));
    std::size_t at = 0;
    for (std::size_t i = 0; i < text.lines.size(); ++i) {
        if (i > 0) {
            payload[at++] = std::byte{'\n'};
        }
        // Not memcpy: an empty line's data() may be null, undefined for memcpy even for 0 bytes.
        std::ranges::copy(std::as_bytes(std::span{text.lines[i]}),
                          payload.begin() + static_cast<std::ptrdiff_t>(at));
        at += text.lines[i].size();
    }
    at = (at + 3) / 4 * 4;
    for (std::size_t line = 0; line < text.spans.size(); ++line) {
        for (const text::Span& span : text.spans[line]) {
            const std::array<std::uint32_t, 3> numbers{
                static_cast<std::uint32_t>(line), span.start,
                (span.length << 8U) | static_cast<std::uint32_t>(span.style)};
            std::memcpy(payload.data() + at, numbers.data(), sizeof(numbers));
            at += sizeof(numbers);
        }
    }
    for (const text::PlaceholderHeading& heading : text.headings) {
        const std::array<std::uint32_t, 3> numbers{
            heading.line, static_cast<std::uint32_t>(heading.kind), heading.number};
        std::memcpy(payload.data() + at, numbers.data(), sizeof(numbers));
        at += sizeof(numbers);
    }
    return payload;
}

bool text_payload_fits(std::uint32_t lines, std::uint32_t bytes, std::uint32_t spans,
                       std::uint32_t headings, const text::Limits& limits) {
    // The limits as the helper was given them (encode_text_request).
    const std::uint64_t max_bytes = std::min(limits.max_bytes, kMaxTextBytes);
    const std::uint64_t max_line_bytes = std::min(limits.max_line_bytes, kMaxTextLineBytes);
    const std::uint64_t tab_width = std::min(limits.tab_width, kMaxTabWidth);
    // Each byte read becomes at most a tab's spaces or a character of 3 bytes in UTF-8 (cp1252,
    // UTF-16, U+FFFD), and one more U+FFFD can end the text.
    const std::uint64_t most_bytes = (max_bytes + 1) * std::max<std::uint64_t>(tab_width, 4);
    return (lines != 0 || bytes == 0) && bytes <= most_bytes &&
           std::uint64_t{bytes} <= std::uint64_t{lines} * (max_line_bytes + 1) &&
           std::uint64_t{spans} <= std::uint64_t{bytes} && headings <= lines &&
           headings <= text::kMaxPlaceholderHeadings;
}

bool decode_text_payload(std::span<const std::byte> payload, std::uint32_t lines,
                         std::uint32_t bytes, std::uint32_t spans, std::uint32_t headings,
                         bool coloured, const text::Limits& limits, text::Text& text) {
    if (!text_payload_fits(lines, bytes, spans, headings, limits) ||
        payload.size() != text_payload_size(bytes, spans, headings)) {
        return false;
    }
    const std::string_view all{reinterpret_cast<const char*>(payload.data()),  // NOLINT: bytes
                               bytes};
    text.lines.clear();
    text.lines.reserve(lines);
    std::string_view rest = all;
    for (std::uint32_t i = 0; i < lines; ++i) {
        const std::size_t end = rest.find('\n');
        if ((end == std::string_view::npos) != (i + 1 == lines)) {
            return false;
        }
        const std::string_view line = rest.substr(0, end);
        if (line.size() > limits.max_line_bytes) {
            return false;
        }
        text.lines.emplace_back(line);
        rest = end == std::string_view::npos ? std::string_view{} : rest.substr(end + 1);
    }
    text.spans.clear();
    if (spans > 0 || coloured) {
        text.spans.assign(lines, {});
        std::size_t at = text_payload_size(bytes, 0, 0);
        std::uint64_t previous_line = 0;
        std::uint64_t previous_end = 0;
        for (std::uint32_t i = 0; i < spans; ++i) {
            std::array<std::uint32_t, 3> numbers{};
            std::memcpy(numbers.data(), payload.data() + at, sizeof(numbers));
            at += sizeof(numbers);
            const std::uint32_t line = numbers[0];
            const std::uint32_t start = numbers[1];
            const std::uint32_t length = numbers[2] >> 8U;
            const std::uint32_t style = numbers[2] & 0xFFU;
            if (line >= lines || length == 0 || style >= text::kStyleCount ||
                (line == previous_line && start < previous_end && i > 0) || line < previous_line ||
                std::uint64_t{start} + length > text.lines[line].size()) {
                return false;
            }
            text.spans[line].push_back(
                {.start = start, .length = length, .style = static_cast<text::Style>(style)});
            previous_line = line;
            previous_end = std::uint64_t{start} + length;
        }
    }
    text.headings.clear();
    if (headings > 0) {
        text.headings.reserve(headings);
        std::size_t at = text_payload_size(bytes, spans, 0);
        std::uint32_t previous_line = 0;
        for (std::uint32_t i = 0; i < headings; ++i) {
            std::array<std::uint32_t, 3> numbers{};
            std::memcpy(numbers.data(), payload.data() + at, sizeof(numbers));
            at += sizeof(numbers);
            const std::uint32_t line = numbers[0];
            const std::uint32_t kind = numbers[1];
            const std::uint32_t number = numbers[2];
            if (line >= lines || (i > 0 && line <= previous_line) || !text.lines[line].empty() ||
                kind >= text::kHeadingKindCount || number == 0 ||
                number > text::kMaxHeadingNumber) {
                return false;
            }
            text.headings.push_back(
                {.line = line, .kind = static_cast<text::HeadingKind>(kind), .number = number});
            previous_line = line;
        }
    }
    return true;
}

namespace {

void push_u8(std::vector<std::byte>& out, std::uint8_t value) {
    out.push_back(static_cast<std::byte>(value));
}

void push_u32(std::vector<std::byte>& out, std::uint32_t value) {
    const std::size_t at = out.size();
    out.resize(at + sizeof(value));
    std::memcpy(out.data() + at, &value, sizeof(value));
}

void push_string(std::vector<std::byte>& out, std::string_view text) {
    push_u32(out, static_cast<std::uint32_t>(text.size()));
    if (!text.empty()) {
        const std::size_t at = out.size();
        out.resize(at + text.size());
        std::ranges::copy(std::as_bytes(std::span{text}),
                          out.begin() + static_cast<std::ptrdiff_t>(at));
    }
}

void push_inlines(std::vector<std::byte>& out, std::span<const text::InlineRun> runs) {
    push_u32(out, static_cast<std::uint32_t>(runs.size()));
    for (const text::InlineRun& run : runs) {
        push_u8(out, static_cast<std::uint8_t>(run.style));
        push_string(out, run.text);
    }
}

bool read_u8(std::span<const std::byte> in, std::size_t& at, std::uint8_t& out) noexcept {
    if (in.size() - at < 1) {
        return false;
    }
    out = static_cast<std::uint8_t>(in[at++]);
    return true;
}

bool read_u32(std::span<const std::byte> in, std::size_t& at, std::uint32_t& out) noexcept {
    if (in.size() - at < sizeof(out)) {
        return false;
    }
    std::memcpy(&out, in.data() + at, sizeof(out));
    at += sizeof(out);
    return true;
}

bool read_string(std::span<const std::byte> in, std::size_t& at, std::size_t max_len,
                 std::size_t& budget, std::string& out) {
    std::uint32_t len = 0;
    if (!read_u32(in, at, len) || len > max_len || len > budget || in.size() - at < len) {
        return false;
    }
    const auto* chars = reinterpret_cast<const char*>(in.data() + at);  // NOLINT: bytes
    out.assign(chars, len);
    at += len;
    budget -= len;
    return true;
}

bool read_inlines(std::span<const std::byte> in, std::size_t& at, std::size_t& budget,
                  std::size_t& total_runs, std::vector<text::InlineRun>& out) {
    std::uint32_t count = 0;
    if (!read_u32(in, at, count) || count > text::kMaxMarkdownRunsPerBlock ||
        count > text::kMaxMarkdownTotalRuns - total_runs || (in.size() - at) / 5 < count) {
        return false;
    }
    out.clear();
    out.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        std::uint8_t style = 0;
        std::string text_piece;
        if (!read_u8(in, at, style) || style >= text::kInlineStyleCount ||
            !read_string(in, at, text::kMaxMarkdownTextBytes, budget, text_piece)) {
            return false;
        }
        out.push_back(
            {.text = std::move(text_piece), .style = static_cast<text::InlineStyle>(style)});
    }
    total_runs += count;
    return true;
}

}  // namespace

std::vector<std::byte> encode_markdown_payload(const text::MarkdownDocument& doc) {
    std::vector<std::byte> out;
    push_u32(out, static_cast<std::uint32_t>(doc.blocks.size()));
    push_u8(out, doc.truncated ? 1 : 0);
    push_u8(out, 0);
    push_u8(out, 0);
    push_u8(out, 0);
    for (const text::MarkdownBlock& block : doc.blocks) {
        push_u8(out, static_cast<std::uint8_t>(block.kind));
        push_u8(out, block.level);
        push_u8(out, static_cast<std::uint8_t>(block.task));
        push_u8(out, 0);
        push_string(out, cut_utf8_bytes(block.marker, text::kMaxMarkdownMarkerBytes));
        switch (block.kind) {
            case text::BlockKind::heading:
            case text::BlockKind::paragraph:
            case text::BlockKind::list_item:
            case text::BlockKind::blockquote:
                push_inlines(out, block.inlines);
                break;
            case text::BlockKind::code_block: {
                push_u32(out, static_cast<std::uint32_t>(block.code_lines.size()));
                for (const std::string& line : block.code_lines) {
                    push_string(out, line);
                }
                std::uint32_t span_count = 0;
                for (const std::vector<text::Span>& line_spans : block.code_spans) {
                    span_count += static_cast<std::uint32_t>(line_spans.size());
                }
                push_u32(out, span_count);
                for (std::size_t line = 0; line < block.code_spans.size(); ++line) {
                    for (const text::Span& span : block.code_spans[line]) {
                        push_u32(out, static_cast<std::uint32_t>(line));
                        push_u32(out, span.start);
                        push_u32(out, (span.length << 8U) | static_cast<std::uint32_t>(span.style));
                    }
                }
                break;
            }
            case text::BlockKind::rule:
                break;
            case text::BlockKind::table: {
                const std::size_t cols = block.alignments.size();
                push_u32(out, static_cast<std::uint32_t>(cols));
                for (const text::TableAlign align : block.alignments) {
                    push_u8(out, static_cast<std::uint8_t>(align));
                }
                push_u32(out, static_cast<std::uint32_t>(block.table_rows.size()));
                for (const auto& row : block.table_rows) {
                    for (std::size_t c = 0; c < cols; ++c) {
                        if (c < row.size()) {
                            push_inlines(out, row[c]);
                        } else {
                            push_inlines(out, {});
                        }
                    }
                }
                break;
            }
        }
    }
    return out;
}

std::optional<text::MarkdownDocument> decode_markdown_payload(std::span<const std::byte> payload) {
    if (payload.size() > text::kMaxMarkdownPayloadBytes) {
        return std::nullopt;
    }
    std::size_t at = 0;
    std::uint32_t block_count = 0;
    std::uint8_t truncated = 0;
    std::uint8_t pad0 = 0;
    std::uint8_t pad1 = 0;
    std::uint8_t pad2 = 0;
    if (!read_u32(payload, at, block_count) || !read_u8(payload, at, truncated) ||
        !read_u8(payload, at, pad0) || !read_u8(payload, at, pad1) || !read_u8(payload, at, pad2) ||
        block_count > text::kMaxMarkdownBlocks || truncated > 1 || pad0 != 0 || pad1 != 0 ||
        pad2 != 0 || (payload.size() - at) / 8 < block_count) {
        return std::nullopt;
    }
    text::MarkdownDocument doc;
    doc.truncated = truncated != 0;
    doc.blocks.reserve(block_count);
    std::size_t budget = text::kMaxMarkdownTextBytes;
    std::size_t marker_budget = text::kMaxMarkdownBlocks * text::kMaxMarkdownMarkerBytes;
    std::size_t total_runs = 0;
    std::size_t total_table_cells = 0;
    for (std::uint32_t b = 0; b < block_count; ++b) {
        std::uint8_t kind_raw = 0;
        std::uint8_t level = 0;
        std::uint8_t task_raw = 0;
        std::uint8_t reserved = 0;
        if (!read_u8(payload, at, kind_raw) || !read_u8(payload, at, level) ||
            !read_u8(payload, at, task_raw) || !read_u8(payload, at, reserved) ||
            kind_raw >= text::kBlockKindCount || task_raw >= text::kTaskStateCount ||
            reserved != 0) {
            return std::nullopt;
        }
        text::MarkdownBlock block;
        block.kind = static_cast<text::BlockKind>(kind_raw);
        block.level = level;
        block.task = static_cast<text::TaskState>(task_raw);
        if (!read_string(payload, at, text::kMaxMarkdownMarkerBytes, marker_budget, block.marker)) {
            return std::nullopt;
        }
        switch (block.kind) {
            case text::BlockKind::heading:
                if (block.level < 1 || block.level > 6 ||
                    !read_inlines(payload, at, budget, total_runs, block.inlines)) {
                    return std::nullopt;
                }
                break;
            case text::BlockKind::paragraph:
                if (!read_inlines(payload, at, budget, total_runs, block.inlines)) {
                    return std::nullopt;
                }
                break;
            case text::BlockKind::list_item:
                if (block.level >= text::kMaxMarkdownNesting ||
                    !read_inlines(payload, at, budget, total_runs, block.inlines)) {
                    return std::nullopt;
                }
                break;
            case text::BlockKind::blockquote:
                if (block.level < 1 || block.level > text::kMaxMarkdownNesting ||
                    !read_inlines(payload, at, budget, total_runs, block.inlines)) {
                    return std::nullopt;
                }
                break;
            case text::BlockKind::code_block: {
                std::uint32_t line_count = 0;
                if (!read_u32(payload, at, line_count) ||
                    line_count > text::kMaxMarkdownCodeLines ||
                    (payload.size() - at) / 4 < line_count) {
                    return std::nullopt;
                }
                block.code_lines.reserve(line_count);
                std::size_t code_bytes = 0;
                for (std::uint32_t l = 0; l < line_count; ++l) {
                    std::string line;
                    if (!read_string(payload, at, text::kMaxMarkdownTextBytes, budget, line)) {
                        return std::nullopt;
                    }
                    code_bytes += line.size();
                    block.code_lines.push_back(std::move(line));
                }
                std::uint32_t span_count = 0;
                if (!read_u32(payload, at, span_count) || span_count > code_bytes ||
                    (payload.size() - at) / 12 < span_count) {
                    return std::nullopt;
                }
                if (span_count > 0) {
                    block.code_spans.assign(line_count, {});
                    std::uint64_t prev_line = 0;
                    std::uint64_t prev_end = 0;
                    for (std::uint32_t s = 0; s < span_count; ++s) {
                        std::uint32_t line = 0;
                        std::uint32_t start = 0;
                        std::uint32_t packed = 0;
                        if (!read_u32(payload, at, line) || !read_u32(payload, at, start) ||
                            !read_u32(payload, at, packed)) {
                            return std::nullopt;
                        }
                        const std::uint32_t length = packed >> 8U;
                        const std::uint32_t style = packed & 0xFFU;
                        if (line >= line_count || length == 0 || style >= text::kStyleCount ||
                            line < prev_line || (s > 0 && line == prev_line && start < prev_end) ||
                            std::uint64_t{start} + length > block.code_lines[line].size()) {
                            return std::nullopt;
                        }
                        block.code_spans[line].push_back(
                            {.start = start,
                             .length = length,
                             .style = static_cast<text::Style>(style)});
                        prev_line = line;
                        prev_end = std::uint64_t{start} + length;
                    }
                }
                break;
            }
            case text::BlockKind::rule:
                break;
            case text::BlockKind::table: {
                std::uint32_t col_count = 0;
                if (!read_u32(payload, at, col_count) || col_count == 0 ||
                    col_count > text::kMaxMarkdownTableCols || payload.size() - at < col_count) {
                    return std::nullopt;
                }
                block.alignments.reserve(col_count);
                for (std::uint32_t c = 0; c < col_count; ++c) {
                    std::uint8_t align = 0;
                    if (!read_u8(payload, at, align) || align >= text::kTableAlignCount) {
                        return std::nullopt;
                    }
                    block.alignments.push_back(static_cast<text::TableAlign>(align));
                }
                std::uint32_t row_count = 0;
                if (!read_u32(payload, at, row_count) || row_count > text::kMaxMarkdownTableRows ||
                    row_count >
                        (text::kMaxMarkdownTotalTableCells - total_table_cells) / col_count ||
                    (payload.size() - at) / (std::size_t{col_count} * 4) < row_count) {
                    return std::nullopt;
                }
                total_table_cells += std::size_t{row_count} * col_count;
                block.table_rows.reserve(row_count);
                for (std::uint32_t r = 0; r < row_count; ++r) {
                    std::vector<std::vector<text::InlineRun>> row;
                    row.reserve(col_count);
                    for (std::uint32_t c = 0; c < col_count; ++c) {
                        std::vector<text::InlineRun> cell;
                        if (!read_inlines(payload, at, budget, total_runs, cell)) {
                            return std::nullopt;
                        }
                        row.push_back(std::move(cell));
                    }
                    block.table_rows.push_back(std::move(row));
                }
                break;
            }
        }
        doc.blocks.push_back(std::move(block));
    }
    if (at != payload.size()) {
        return std::nullopt;
    }
    return doc;
}

std::vector<std::byte> encode_text_request(const text::Limits& limits, std::string_view name,
                                           std::string_view mime) {
    name = name.substr(0, kMaxField);
    mime = mime.substr(0, kMaxField);
    const TextRequest request{
        .magic = kRequestMagic,
        .kind = Kind::text,
        .max_bytes = static_cast<std::uint32_t>(std::min(limits.max_bytes, kMaxTextBytes)),
        .max_line_bytes =
            static_cast<std::uint32_t>(std::min(limits.max_line_bytes, kMaxTextLineBytes)),
        .max_lines = static_cast<std::uint32_t>(
            std::min<std::size_t>(limits.max_lines, std::numeric_limits<std::uint32_t>::max())),
        .tab_width = static_cast<std::uint16_t>(std::min(limits.tab_width, kMaxTabWidth)),
        .name_length = static_cast<std::uint8_t>(name.size()),
        .mime_length = static_cast<std::uint8_t>(mime.size()),
        .tail = static_cast<std::uint8_t>(limits.tail ? 1 : 0),
        .markdown = static_cast<std::uint8_t>(limits.markdown ? 1 : 0),
        .reserved = {}};
    std::vector<std::byte> bytes(sizeof(request) + name.size() + mime.size());
    std::memcpy(bytes.data(), &request, sizeof(request));
    std::memcpy(bytes.data() + sizeof(request), name.data(), name.size());
    std::memcpy(bytes.data() + sizeof(request) + name.size(), mime.data(), mime.size());
    return bytes;
}

std::optional<TextAsk> decode_text_request(std::span<const std::byte> bytes) {
    TextRequest request;
    if (bytes.size() < sizeof(request)) {
        return std::nullopt;
    }
    std::memcpy(&request, bytes.data(), sizeof(request));
    if (request.magic != kRequestMagic || request.kind != Kind::text ||
        bytes.size() != sizeof(request) + request.name_length + request.mime_length ||
        request.max_bytes == 0 || request.max_bytes > kMaxTextBytes ||
        request.max_line_bytes == 0 || request.max_line_bytes > kMaxTextLineBytes ||
        request.tab_width == 0 || request.tab_width > kMaxTabWidth || request.tail > 1 ||
        request.markdown > 1 || request.reserved[0] != 0 || request.reserved[1] != 0) {
        return std::nullopt;
    }
    const auto* chars = reinterpret_cast<const char*>(bytes.data());  // NOLINT: bytes
    TextAsk ask;
    ask.limits = {.max_bytes = request.max_bytes,
                  .max_line_bytes = request.max_line_bytes,
                  .max_lines = request.max_lines,
                  .tab_width = request.tab_width,
                  .tail = request.tail != 0,
                  .markdown = request.markdown != 0};
    ask.name.assign(chars + sizeof(request), request.name_length);
    ask.mime.assign(chars + sizeof(request) + request.name_length, request.mime_length);
    return ask;
}

namespace {

struct EntryRecord {
    std::uint8_t type{0};
    std::uint8_t unreadable{0};
    std::uint16_t reserved{0};
    std::uint32_t mode{0};
    std::int64_t mtime{0};
    std::uint64_t size{0};
    std::uint64_t packed{0};
    std::uint64_t locator{0};
    std::uint32_t path_length{0};
    std::uint32_t link_length{0};
};

static_assert(sizeof(EntryRecord) == 48);

constexpr std::size_t padded(std::size_t bytes) { return (bytes + 7) & ~std::size_t{7}; }

}  // namespace

std::vector<std::byte> encode_archive_payload(const std::vector<archive::Entry>& entries) {
    std::vector<std::byte> out;
    for (const archive::Entry& entry : entries) {
        const EntryRecord record{.type = static_cast<std::uint8_t>(entry.type),
                                 .unreadable = static_cast<std::uint8_t>(entry.unreadable),
                                 .reserved = 0,
                                 .mode = entry.mode,
                                 .mtime = entry.mtime,
                                 .size = entry.size,
                                 .packed = entry.packed,
                                 .locator = entry.locator,
                                 .path_length = static_cast<std::uint32_t>(entry.path.size()),
                                 .link_length = static_cast<std::uint32_t>(entry.link.size())};
        const std::size_t at = out.size();
        out.resize(at + sizeof(record) + padded(entry.path.size() + entry.link.size()));
        std::memcpy(out.data() + at, &record, sizeof(record));
        std::ranges::copy(std::as_bytes(std::span{entry.path}),
                          out.begin() + static_cast<std::ptrdiff_t>(at + sizeof(record)));
        std::ranges::copy(
            std::as_bytes(std::span{entry.link}),
            out.begin() + static_cast<std::ptrdiff_t>(at + sizeof(record) + entry.path.size()));
    }
    return out;
}

std::optional<std::vector<archive::Entry>> decode_archive_payload(
    std::span<const std::byte> payload, std::uint32_t count, const archive::Limits& limits) {
    if (count > limits.max_entries) {
        return std::nullopt;
    }
    std::vector<archive::Entry> entries;
    entries.reserve(count);
    std::size_t at = 0;
    for (std::uint32_t i = 0; i < count; ++i) {
        EntryRecord record;
        if (payload.size() - at < sizeof(record)) {
            return std::nullopt;
        }
        std::memcpy(&record, payload.data() + at, sizeof(record));
        at += sizeof(record);
        if (record.type > static_cast<std::uint8_t>(archive::Type::other) ||
            record.unreadable > static_cast<std::uint8_t>(archive::Unreadable::kind) ||
            record.mode > 07777 || record.path_length > limits.max_path_bytes ||
            record.link_length > limits.max_path_bytes ||
            payload.size() - at < padded(std::size_t{record.path_length} + record.link_length)) {
            return std::nullopt;
        }
        archive::Entry entry;
        entry.type = static_cast<archive::Type>(record.type);
        entry.unreadable = static_cast<archive::Unreadable>(record.unreadable);
        entry.mode = record.mode;
        entry.mtime = record.mtime;
        entry.size = record.size;
        entry.packed = record.packed;
        entry.locator = record.locator;
        const auto* chars = reinterpret_cast<const char*>(payload.data() + at);  // NOLINT: bytes
        entry.path.assign(chars, record.path_length);
        entry.link.assign(chars + record.path_length, record.link_length);
        at += padded(std::size_t{record.path_length} + record.link_length);
        entries.push_back(std::move(entry));
    }
    if (at != payload.size()) {
        return std::nullopt;
    }
    return entries;
}

ArchiveReadRequest encode_archive_read(archive::Format format, const archive::Entry& entry,
                                       std::uint64_t max_bytes) {
    ArchiveReadRequest request;
    request.format = static_cast<std::uint8_t>(format);
    request.type = static_cast<std::uint8_t>(entry.type);
    request.unreadable = static_cast<std::uint8_t>(entry.unreadable);
    request.max_bytes = max_bytes;
    request.size = entry.size;
    request.locator = entry.locator;
    return request;
}

std::optional<archive::Entry> decode_archive_read(const ArchiveReadRequest& request,
                                                  archive::Format& format) {
    if (request.magic != kRequestMagic || request.kind != Kind::archive_read ||
        request.format > static_cast<std::uint8_t>(archive::Format::gzip) ||
        request.type > static_cast<std::uint8_t>(archive::Type::other) ||
        request.unreadable > static_cast<std::uint8_t>(archive::Unreadable::kind)) {
        return std::nullopt;
    }
    format = static_cast<archive::Format>(request.format);
    archive::Entry entry;
    entry.type = static_cast<archive::Type>(request.type);
    entry.unreadable = static_cast<archive::Unreadable>(request.unreadable);
    entry.size = request.size;
    entry.locator = request.locator;
    return entry;
}

}  // namespace nordend::isolate::protocol
