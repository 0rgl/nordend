// Fuzzes the document family (0.16.5): the restricted XML parser directly and every document
// format (CSV, TSV, RTF, ODT, ODS, ODP, DOCX, XLSX, PPTX, EPUB) through a memfd with normal and
// tiny limits, just as nordend-preview runs them.
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <sys/mman.h>
#include <unistd.h>
#include <vector>

#include "nordend/formats/document/document.hpp"
#include "xml.hpp"

namespace {

struct CountingVisitor final : nordend::formats::document::xml::Visitor {
    std::size_t events{0};

    bool on_start(
        std::string_view /*name*/,
        const std::vector<nordend::formats::document::xml::Attribute>& /*attrs*/) override {
        return ++events < 10'000;
    }

    bool on_end(std::string_view /*name*/) override { return ++events < 10'000; }

    bool on_text(std::string_view /*text*/) override { return ++events < 10'000; }
};

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    if (size < 2) {
        return 0;
    }
    using nordend::formats::document::Format;
    static constexpr std::array<Format, 10> kFormats{
        Format::csv, Format::tsv,  Format::rtf,  Format::odt,  Format::ods,
        Format::odp, Format::docx, Format::xlsx, Format::pptx, Format::epub,
    };
    static constexpr std::array<nordend::text::Limits, 4> kLimits{{
        {},
        {.max_bytes = 8192, .max_line_bytes = 256, .max_lines = 40, .tab_width = 4, .tail = false},
        {.max_bytes = 128, .max_line_bytes = 12, .max_lines = 10, .tab_width = 4, .tail = false},
        {.max_bytes = 7, .max_line_bytes = 1, .max_lines = 2, .tab_width = 1, .tail = false},
    }};

    const std::span<const std::uint8_t> all{data, size};
    const std::uint8_t selector = all[0];
    const std::span<const std::uint8_t> payload = all.subspan(1);

    if (selector % 11U == 10U) {
        CountingVisitor visitor;
        static_cast<void>(nordend::formats::document::xml::parse(
            std::string_view{reinterpret_cast<const char*>(payload.data()),  // NOLINT: bytes
                             payload.size()},
            visitor));
        return 0;
    }

    const Format format = kFormats.at(selector % kFormats.size());
    const nordend::text::Limits limits = kLimits.at((selector / kFormats.size()) % kLimits.size());
    const int fd = ::memfd_create("fuzz-doc", MFD_CLOEXEC);
    if (fd < 0) {
        return 0;
    }
    if (::write(fd, payload.data(), payload.size()) == static_cast<ssize_t>(payload.size())) {
        static_cast<void>(nordend::formats::document::read_format(fd, format, limits));
    }
    ::close(fd);
    return 0;
}
