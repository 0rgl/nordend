#pragma once

// What Nordend and its preview helper say to each other, on a private SOCK_SEQPACKET socket
// (one message per packet). Nordend sends a request with the file's descriptor; the helper
// answers a picture with the result and a sealed memfd holding its pixels, a text with the result
// and a sealed memfd holding its lines, or the information as text fields. A helper leaving after
// its idle time first sends a goodbye, so that a request racing with its exit is sent again to a
// new one. This is the protocol engines' manifests name (engines::kProtocol): a change to these
// messages raises both.

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "nordend/archive/archive.hpp"
#include "nordend/picture/photo_info.hpp"
#include "nordend/text/pdf_info.hpp"
#include "nordend/text/text.hpp"

namespace nordend::isolate::protocol {

// The descriptor the helper finds its socket on.
inline constexpr int kSocketFd = 3;

// The end of a pipe the helper only holds, as every process it forks does: Nordend sees it closed
// once they are all gone, their memory with them.
inline constexpr int kAliveFd = 4;

inline constexpr std::uint32_t kRequestMagic = 0x4E505251;   // "NPRQ"
inline constexpr std::uint32_t kResponseMagic = 0x4E505253;  // "NPRS"
inline constexpr std::uint32_t kGoodbyeMagic = 0x4E504259;   // "NPBY"
inline constexpr std::uint32_t kInfoMagic = 0x4E50494E;      // "NPIN"
inline constexpr std::uint32_t kPdfInfoMagic = 0x4E505046;   // "NPPF"

inline constexpr std::size_t kMaxDetail = 1024;
inline constexpr std::size_t kMaxPacket = 8192;
inline constexpr std::size_t kMaxField = 255;  // bytes of one information field, at most

// The helper's exit status when it could not build its cage: it never works without one.
inline constexpr int kSandboxFailedExit = 3;

// What Nordend asks for.
// Four bytes, for a request laid out without padding.
enum class Kind : std::uint32_t {  // NOLINT(performance-enum-size)
    picture = 0,                   // the file's picture, max_width x max_height at most
    photo_info = 1,                // what the file says about itself (EXIF)
    text = 2,                      // the file's text (TextRequest)
    archive_list = 3,              // an archive's entries (ArchiveListRequest)
    archive_read = 4,  // one entry's bytes, into a second descriptor (ArchiveReadRequest)
    pdf_info = 5,      // a PDF's metadata (PdfInfo)
    font = 6,          // bounded specimen, with family, style and version in the response detail
};

inline constexpr std::uint32_t kFlagJumpsQueue = 1U;  // picture currently shown in Quick Look

struct Request {
    std::uint32_t magic{kRequestMagic};
    Kind kind{Kind::picture};
    std::uint32_t max_width{0};
    std::uint32_t max_height{0};
    std::uint32_t flags{0};
};

static_assert(sizeof(Request) == 20);

struct Response {
    std::uint32_t magic{kResponseMagic};
    std::uint8_t failure{0};  // picture::Failure
    std::uint8_t from_preview{0};
    std::uint16_t detail_length{0};  // bytes of detail after this header, at most kMaxDetail
    std::uint32_t width{0};          // the picture in the memfd: width x height RGBA
    std::uint32_t height{0};
    std::uint32_t full_width{0};
    std::uint32_t full_height{0};
    std::uint32_t shown_width{0};
    std::uint32_t shown_height{0};
};

inline constexpr std::uint32_t kTextMagic = 0x4E505458;  // "NPTX"

// What a text request may ask for, at most: a helper refuses more.
inline constexpr std::size_t kMaxTextBytes = std::size_t{16} * 1024 * 1024;
inline constexpr std::size_t kMaxTextLineBytes = std::size_t{64} * 1024;
inline constexpr std::size_t kMaxTabWidth = 16;

// A text request: this, then the file's name and its MIME type (name_length and mime_length
// bytes), for the engine to choose a language by (ROADMAP 3b-2). Never the file's path.
struct TextRequest {
    std::uint32_t magic{kRequestMagic};
    Kind kind{Kind::text};
    std::uint32_t max_bytes{0};
    std::uint32_t max_line_bytes{0};
    std::uint32_t max_lines{0};  // 0: no limit
    std::uint16_t tab_width{0};
    std::uint8_t name_length{0};
    std::uint8_t mime_length{0};
    std::uint8_t tail{0};      // 1: the file's end (text::Limits::tail)
    std::uint8_t markdown{0};  // 1: also parse Markdown (text::Limits::markdown)
    std::array<std::uint8_t, 2> reserved{};
};

static_assert(sizeof(TextRequest) == 28);

// A text answer: this, then detail_length bytes of detail and language_length bytes of the
// language's name; with failure none and something to send, a sealed memfd holding the payload
// (encode_text_payload, followed by markdown_bytes from encode_markdown_payload when > 0).
struct TextResponse {
    std::uint32_t magic{kTextMagic};
    std::uint8_t failure{0};   // text::Failure: none, binary or unreadable
    std::uint8_t encoding{0};  // text::Encoding
    std::uint8_t truncated{0};
    std::uint8_t crlf{0};
    std::uint32_t lines{0};
    std::uint32_t bytes{0};          // of the lines joined by '\n'
    std::uint32_t spans{0};          // coloured pieces, all lines together
    std::uint16_t detail_length{0};  // at most kMaxDetail
    std::uint8_t language_length{0};
    std::uint8_t tail{0};       // 1: the lines are the file's end (text::Text::tail)
    std::uint8_t extracted{0};  // 1: extracted from a document (text::Text::extracted)
    std::array<std::uint8_t, 3> reserved{};
    std::uint32_t markdown_bytes{0};  // bytes of MarkdownDocument payload after the text payload
    std::uint32_t headings{0};        // placeholder headings (Slide N, Sheet N) after the spans
};

static_assert(sizeof(TextResponse) == 36);

// A text's payload: its lines joined by '\n' (bytes), zeros to a multiple of 4, then each span
// as three 32-bit numbers (line, start, length << 8 | style), then each placeholder heading as
// three 32-bit numbers (line, kind, number). Spans come in order of lines, then of starts;
// placeholder headings come in strictly increasing line order.
[[nodiscard]] std::vector<std::byte> encode_text_payload(const text::Text& text,
                                                         std::uint32_t& bytes, std::uint32_t& spans,
                                                         std::uint32_t& headings);

// The payload's size for bytes, spans and placeholder headings.
[[nodiscard]] std::size_t text_payload_size(std::uint32_t bytes, std::uint32_t spans,
                                            std::uint32_t headings = 0);

// Whether lines, bytes, spans and placeholder headings can make a payload within limits, before
// it is read: no more bytes than limits.max_bytes of a file can become, every line at most
// limits.max_line_bytes and its '\n', every span at least a byte, at most one placeholder heading
// per line and within kMaxPlaceholderHeadings.
[[nodiscard]] bool text_payload_fits(std::uint32_t lines, std::uint32_t bytes, std::uint32_t spans,
                                     std::uint32_t headings, const text::Limits& limits);

// Lines, spans and placeholder headings back from a payload (text's lines, spans and headings
// set; its spans one per line when spans > 0 or coloured is true); false unless every line is
// within limits.max_line_bytes, every span is inside its line, after the one before, of a known
// style, and every placeholder heading names a distinct empty line in ascending order with a
// known kind and number in [1, kMaxHeadingNumber].
[[nodiscard]] bool decode_text_payload(std::span<const std::byte> payload, std::uint32_t lines,
                                       std::uint32_t bytes, std::uint32_t spans,
                                       std::uint32_t headings, bool coloured,
                                       const text::Limits& limits, text::Text& text);

// Rendered Markdown payload (appended after the text payload in the same sealed memfd), and back;
// nullopt if malformed or exceeding text::kMaxMarkdown* limits.
[[nodiscard]] std::vector<std::byte> encode_markdown_payload(const text::MarkdownDocument& doc);
[[nodiscard]] std::optional<text::MarkdownDocument> decode_markdown_payload(
    std::span<const std::byte> payload);

// What a text request asks for.
struct TextAsk {
    text::Limits limits;
    std::string name;
    std::string mime;
};

// A text request as one packet (name and mime cut at kMaxField bytes), and back; nullopt when the
// bytes are not one or ask for more than the limits above (a zero limit included).
[[nodiscard]] std::vector<std::byte> encode_text_request(const text::Limits& limits,
                                                         std::string_view name,
                                                         std::string_view mime);
[[nodiscard]] std::optional<TextAsk> decode_text_request(std::span<const std::byte> bytes);

inline constexpr std::uint32_t kArchiveListMagic = 0x4E50414C;  // "NPAL"
inline constexpr std::uint32_t kArchiveReadMagic = 0x4E504152;  // "NPAR"

// The most an archive's listing may weigh (entries and names): a helper refuses more.
inline constexpr std::size_t kMaxArchivePayload = std::size_t{512} * 1024 * 1024;

// An archive's entries, asked for with the archive's descriptor.
struct ArchiveListRequest {
    std::uint32_t magic{kRequestMagic};
    Kind kind{Kind::archive_list};
    std::uint32_t max_entries{0};
    std::uint32_t max_path_bytes{0};
};

// The answer: this, then detail_length bytes of detail; with entries, a sealed memfd holding
// them (encode_archive_payload).
struct ArchiveListResponse {
    std::uint32_t magic{kArchiveListMagic};
    std::uint8_t failure{0};  // archive::Failure
    std::uint8_t format{0};   // archive::Format
    std::uint16_t detail_length{0};
    std::uint32_t entries{0};
    std::uint32_t payload_bytes{0};
};

// One entry's bytes, asked for with the archive's descriptor and the one to write them to. The
// entry travels back as the listing gave it, without its names (the engine finds it by locator).
struct ArchiveReadRequest {
    std::uint32_t magic{kRequestMagic};
    Kind kind{Kind::archive_read};
    std::uint8_t format{0};
    std::uint8_t type{0};
    std::uint8_t unreadable{0};
    std::uint8_t reserved{0};
    std::uint32_t reserved2{0};
    std::uint64_t max_bytes{0};
    std::uint64_t size{0};
    std::uint64_t locator{0};
};

struct ArchiveReadResponse {
    std::uint32_t magic{kArchiveReadMagic};
    std::uint8_t failure{0};
    std::uint8_t reserved{0};
    std::uint16_t detail_length{0};
    std::uint64_t bytes{0};
};

// The entries as one payload: each a fixed record (type, unreadable, mode, mtime, size, packed,
// locator, the lengths of its path and link), then its path and link, padded to 8 bytes.
[[nodiscard]] std::vector<std::byte> encode_archive_payload(
    const std::vector<archive::Entry>& entries);

// The entries back from a payload; nullopt unless it holds exactly count entries, each with
// known values and names within limits.
[[nodiscard]] std::optional<std::vector<archive::Entry>> decode_archive_payload(
    std::span<const std::byte> payload, std::uint32_t count, const archive::Limits& limits);

// A read request from an entry, and the entry back from one (path and link empty).
[[nodiscard]] ArchiveReadRequest encode_archive_read(archive::Format format,
                                                     const archive::Entry& entry,
                                                     std::uint64_t max_bytes);
[[nodiscard]] std::optional<archive::Entry> decode_archive_read(const ArchiveReadRequest& request,
                                                                archive::Format& format);

inline constexpr std::size_t kMaxFds = 2;

// A packet received: its bytes and the descriptors that came with it (-1 where none). The
// descriptors are the receiver's to close (close_fds).
struct Packet {
    std::array<std::byte, kMaxPacket> bytes{};
    std::size_t length{0};
    std::array<int, kMaxFds> fds{-1, -1};

    void close_fds();
};

// Sends one packet with up to kMaxFds descriptors. False on an error (errno set); never raises
// SIGPIPE.
[[nodiscard]] bool send_packet(int socket, std::span<const std::byte> bytes,
                               std::span<const int> fds = {});

// Receives one packet; nullopt at the end of the stream (the other side closed) or on an error
// (errno set; 0 at the end). Descriptors beyond kMaxFds are closed.
[[nodiscard]] std::optional<Packet> receive_packet(int socket);

// The same into packet, and nowhere else in memory; false when there is none.
[[nodiscard]] bool receive_packet(int socket, Packet& packet);

// A photo's information as one packet (kInfoMagic, the numbers, then each text field, cut at
// kMaxField bytes), and back; nullopt when the bytes are not that.
[[nodiscard]] std::vector<std::byte> encode_info(const picture::PhotoInfo& info);
[[nodiscard]] std::optional<picture::PhotoInfo> decode_info(std::span<const std::byte> bytes);

// A PDF's metadata as one packet (kPdfInfoMagic, counts/flags, then each text field cut at
// kMaxField bytes on UTF-8 boundaries), and back; nullopt when malformed.
[[nodiscard]] std::vector<std::byte> encode_pdf_info(const text::PdfInfo& info);
[[nodiscard]] std::optional<text::PdfInfo> decode_pdf_info(std::span<const std::byte> bytes);

}  // namespace nordend::isolate::protocol
