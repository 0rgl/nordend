// nordend-preview: Nordend's preview helper (ROADMAP 2b). Started by Nordend with a socket on
// descriptor 3, never by hand: the base engine (data/engines/base.toml). It reads files only
// through the descriptors Nordend sends, turns them into pictures (the image family), texts
// (the text family) or archive listings (the archive family), and answers with the pixels, the
// lines or the entries in a sealed memfd; an archive entry's bytes go to a descriptor Nordend
// sends with the archive's (serve.hpp: how it lives).

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unistd.h>
#include <vector>

#include "nordend/archive/archive.hpp"
#include "nordend/core/i18n.hpp"
#include "nordend/formats/archive/archive.hpp"
#include "nordend/formats/document/document.hpp"
#include "nordend/formats/document/pdf.hpp"
#include "nordend/formats/font.hpp"
#include "nordend/formats/formats.hpp"
#include "nordend/formats/text/markdown.hpp"
#include "nordend/formats/text/read.hpp"
#include "nordend/formats/text/syntax.hpp"
#include "nordend/picture/load.hpp"
#include "protocol.hpp"
#include "serve.hpp"

namespace isolate = nordend::isolate;
namespace protocol = nordend::isolate::protocol;

namespace {

void answer_text(int socket, int file, const protocol::TextAsk& ask) {
    nordend::text::Loaded loaded;
    if (nordend::formats::document::handles(ask.name, ask.mime)) {
        loaded = nordend::formats::document::read(file, ask.name, ask.mime, ask.limits);
    } else {
        loaded = nordend::formats::text::read(file, ask.limits);
        if (loaded.failure == nordend::text::Failure::none) {
            nordend::formats::text::colour(loaded.text, ask.name, ask.mime);
            if (ask.limits.markdown && loaded.text.language == "Markdown") {
                loaded.text.markdown = nordend::formats::text::parse_markdown(loaded.text.lines);
            }
        }
    }
    protocol::TextResponse response;
    response.failure = static_cast<std::uint8_t>(loaded.failure);
    response.encoding = static_cast<std::uint8_t>(loaded.text.encoding);
    response.truncated = loaded.text.truncated ? 1 : 0;
    response.crlf = loaded.text.crlf ? 1 : 0;
    response.tail = loaded.text.tail ? 1 : 0;
    response.extracted = loaded.text.extracted ? 1 : 0;
    std::string_view language;
    int payload = -1;
    if (loaded.failure == nordend::text::Failure::none) {
        language = std::string_view{loaded.text.language}.substr(0, protocol::kMaxField);
        std::uint32_t text_bytes = 0;
        std::uint32_t spans = 0;
        std::uint32_t headings = 0;
        std::vector<std::byte> all =
            protocol::encode_text_payload(loaded.text, text_bytes, spans, headings);
        std::uint32_t markdown_bytes = 0;
        if (loaded.text.markdown) {
            const std::vector<std::byte> md =
                protocol::encode_markdown_payload(*loaded.text.markdown);
            if (md.size() <= nordend::text::kMaxMarkdownPayloadBytes) {
                markdown_bytes = static_cast<std::uint32_t>(md.size());
                all.insert(all.end(), md.begin(), md.end());
            }
        }
        payload = all.empty() ? -1 : isolate::sealed_memfd("nordend-text", all);
        if (!all.empty() && payload < 0) {
            response.failure = static_cast<std::uint8_t>(nordend::text::Failure::unreadable);
            language = {};
        } else {
            response.lines = static_cast<std::uint32_t>(loaded.text.lines.size());
            response.bytes = text_bytes;
            response.spans = spans;
            response.headings = headings;
            response.markdown_bytes = markdown_bytes;
        }
    }
    const std::string_view detail = std::string_view{loaded.detail}.substr(0, protocol::kMaxDetail);
    response.detail_length = static_cast<std::uint16_t>(detail.size());
    response.language_length = static_cast<std::uint8_t>(language.size());
    std::array<std::byte,
               sizeof(protocol::TextResponse) + protocol::kMaxDetail + protocol::kMaxField>
        bytes{};
    std::memcpy(bytes.data(), &response, sizeof(response));
    // std::ranges::copy, not memcpy: an empty string_view's data() may be null, and memcpy from
    // null is undefined even for zero bytes.
    std::ranges::copy(std::as_bytes(std::span{detail}), bytes.begin() + sizeof(response));
    std::ranges::copy(
        std::as_bytes(std::span{language}),
        bytes.begin() + static_cast<std::ptrdiff_t>(sizeof(response) + detail.size()));
    const std::array<int, 1> fds{payload};
    static_cast<void>(protocol::send_packet(
        socket, std::span{bytes}.first(sizeof(response) + detail.size() + language.size()),
        payload >= 0 ? std::span<const int>{fds} : std::span<const int>{}));
    if (payload >= 0) {
        ::close(payload);
    }
}

void answer_archive_list(int socket, int file, const nordend::archive::Limits& limits) {
    nordend::archive::Listing listing = nordend::formats::archive::list(file, limits);
    std::vector<std::byte> payload = protocol::encode_archive_payload(listing.entries);
    if (payload.size() > protocol::kMaxArchivePayload) {
        listing.failure = nordend::archive::Failure::too_large;
        listing.detail = nordend::core::translatable("its list is too large");
        listing.entries.clear();
        payload.clear();
    }
    protocol::ArchiveListResponse response;
    response.failure = static_cast<std::uint8_t>(listing.failure);
    response.format = static_cast<std::uint8_t>(listing.format);
    int entries = -1;
    if (!payload.empty()) {
        entries = isolate::sealed_memfd("nordend-archive", payload);
        if (entries < 0) {
            response.failure = static_cast<std::uint8_t>(nordend::archive::Failure::unreadable);
            listing.detail = nordend::core::translatable("out of memory");
        } else {
            response.entries = static_cast<std::uint32_t>(listing.entries.size());
            response.payload_bytes = static_cast<std::uint32_t>(payload.size());
        }
    }
    const std::string_view detail =
        std::string_view{listing.detail}.substr(0, protocol::kMaxDetail);
    response.detail_length = static_cast<std::uint16_t>(detail.size());
    std::array<std::byte, sizeof(response) + protocol::kMaxDetail> bytes{};
    std::memcpy(bytes.data(), &response, sizeof(response));
    std::ranges::copy(std::as_bytes(std::span{detail}), bytes.begin() + sizeof(response));
    const std::array<int, 1> fds{entries};
    static_cast<void>(
        protocol::send_packet(socket, std::span{bytes}.first(sizeof(response) + detail.size()),
                              entries >= 0 ? std::span<const int>{fds} : std::span<const int>{}));
    if (entries >= 0) {
        ::close(entries);
    }
}

// Entries asked for one after the other (extracting) go on from where the last one stopped.
nordend::formats::archive::Sequence& sequence() {
    static nordend::formats::archive::Sequence kept;
    return kept;
}

void answer_archive_read(int socket, int file, int out, const protocol::ArchiveReadRequest& ask) {
    nordend::archive::Format format{};
    const std::optional<nordend::archive::Entry> entry = protocol::decode_archive_read(ask, format);
    nordend::archive::Read read;
    if (entry) {
        read = sequence().read(file, format, *entry, out, ask.max_bytes);
    } else {
        read.failure = nordend::archive::Failure::unreadable;
        read.detail = nordend::core::translatable("not an entry");
    }
    protocol::ArchiveReadResponse response;
    response.failure = static_cast<std::uint8_t>(read.failure);
    response.bytes = read.bytes;
    const std::string_view detail = std::string_view{read.detail}.substr(0, protocol::kMaxDetail);
    response.detail_length = static_cast<std::uint16_t>(detail.size());
    std::array<std::byte, sizeof(response) + protocol::kMaxDetail> bytes{};
    std::memcpy(bytes.data(), &response, sizeof(response));
    std::ranges::copy(std::as_bytes(std::span{detail}), bytes.begin() + sizeof(response));
    static_cast<void>(
        protocol::send_packet(socket, std::span{bytes}.first(sizeof(response) + detail.size())));
}

void answer_pdf_info(int socket, int file) {
    const std::vector<std::byte> bytes =
        protocol::encode_pdf_info(nordend::formats::document::read_pdf_info(file));
    static_cast<void>(protocol::send_packet(socket, bytes));
}

// One request answered on socket; false when it is not one.
bool answer(int socket, const protocol::Packet& packet, int traced) {
    // Its magic and kind first, then the whole request for that kind.
    std::uint32_t magic = 0;
    protocol::Kind kind{};
    const int file = packet.fds[0];
    if (packet.length < sizeof(magic) + sizeof(kind) || file < 0) {
        return false;  // not Nordend talking
    }
    std::memcpy(&magic, packet.bytes.data(), sizeof(magic));
    std::memcpy(&kind, packet.bytes.data() + sizeof(magic), sizeof(kind));
    const std::span<const std::byte> bytes = std::span{packet.bytes}.first(packet.length);
    protocol::Request request;
    bool understood = magic == protocol::kRequestMagic;
    if (understood && kind == protocol::Kind::archive_list &&
        packet.length == sizeof(protocol::ArchiveListRequest)) {
        protocol::ArchiveListRequest ask;
        std::memcpy(&ask, packet.bytes.data(), sizeof(ask));
        const nordend::archive::Limits most;
        understood = ask.max_entries > 0 && ask.max_entries <= most.max_entries &&
                     ask.max_path_bytes > 0 && ask.max_path_bytes <= most.max_path_bytes;
        if (understood) {
            answer_archive_list(
                socket, file,
                {.max_entries = ask.max_entries, .max_path_bytes = ask.max_path_bytes});
        }
    } else if (understood && kind == protocol::Kind::archive_read &&
               packet.length == sizeof(protocol::ArchiveReadRequest) && packet.fds[1] >= 0) {
        protocol::ArchiveReadRequest ask;
        std::memcpy(&ask, packet.bytes.data(), sizeof(ask));
        answer_archive_read(socket, file, packet.fds[1], ask);
    } else if (understood && kind == protocol::Kind::text) {
        const std::optional<protocol::TextAsk> ask = protocol::decode_text_request(bytes);
        understood = ask.has_value();
        if (ask) {
            answer_text(socket, file, *ask);
        }
    } else if (understood && packet.length == sizeof(request)) {
        std::memcpy(&request, packet.bytes.data(), sizeof(request));
        if (request.kind == protocol::Kind::photo_info) {
            isolate::answer_photo_info(socket, nordend::formats::photo_info(file));
        } else if (request.kind == protocol::Kind::pdf_info) {
            answer_pdf_info(socket, file);
        } else if (request.kind == protocol::Kind::picture ||
                   request.kind == protocol::Kind::font) {
            isolate::answer_picture(socket, file, request,
                                    request.kind == protocol::Kind::font
                                        ? nordend::formats::font_specimen
                                        : nordend::formats::make_picture,
                                    traced);
        } else {
            understood = false;
        }
    } else {
        understood = false;
    }
    return understood;
}

bool reads_entry(const protocol::Packet& packet) {
    protocol::Kind kind{};
    if (packet.length < sizeof(std::uint32_t) + sizeof(kind)) {
        return false;
    }
    std::memcpy(&kind, packet.bytes.data() + sizeof(std::uint32_t), sizeof(kind));
    return kind == protocol::Kind::archive_read;
}

}  // namespace

int main(int argc, char** argv) {
    return isolate::serve(argc, argv,
                          {.warm_up =
                               [] {
                                   isolate::warm_up_pictures(nordend::formats::make_picture,
                                                             nordend::formats::photo_info,
                                                             "shot.jpg");
                               },
                           .answer = answer,
                           .keeps = reads_entry,
                           .forget = [] { sequence().forget(); }});
}
