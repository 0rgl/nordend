#include "nordend/formats/document/document.hpp"

#include <cerrno>
#include <cstddef>
#include <fcntl.h>
#include <string>
#include <string_view>
#include <system_error>
#include <unistd.h>

#include "nordend/core/i18n.hpp"
#include "output.hpp"

namespace nordend::formats::document {
namespace {

std::string_view extension_of(std::string_view name) noexcept {
    const std::size_t dot = name.rfind('.');
    if (dot == std::string_view::npos || dot == 0 || dot + 1 >= name.size()) {
        return {};
    }
    return name.substr(dot);
}

bool iequals_ascii(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        auto ca = static_cast<unsigned char>(a[i]);
        auto cb = static_cast<unsigned char>(b[i]);
        if (ca >= 'A' && ca <= 'Z') {
            ca = static_cast<unsigned char>(ca - 'A' + 'a');
        }
        if (cb >= 'A' && cb <= 'Z') {
            cb = static_cast<unsigned char>(cb - 'A' + 'a');
        }
        if (ca != cb) {
            return false;
        }
    }
    return true;
}

}  // namespace

Format detect(std::string_view name, std::string_view mime) noexcept {
    if (mime == "text/csv" || mime == "text/x-csv" || mime == "text/x-comma-separated-values") {
        return Format::csv;
    }
    if (mime == "text/tab-separated-values") {
        return Format::tsv;
    }
    if (mime == "application/rtf" || mime == "text/rtf") {
        return Format::rtf;
    }
    if (mime == "application/vnd.oasis.opendocument.text") {
        return Format::odt;
    }
    if (mime == "application/vnd.oasis.opendocument.spreadsheet") {
        return Format::ods;
    }
    if (mime == "application/vnd.oasis.opendocument.presentation") {
        return Format::odp;
    }
    if (mime == "application/vnd.openxmlformats-officedocument.wordprocessingml.document") {
        return Format::docx;
    }
    if (mime == "application/vnd.openxmlformats-officedocument.spreadsheetml.sheet") {
        return Format::xlsx;
    }
    if (mime == "application/vnd.openxmlformats-officedocument.presentationml.presentation") {
        return Format::pptx;
    }
    if (mime == "application/epub+zip") {
        return Format::epub;
    }
    const std::string_view ext = extension_of(name);
    if (iequals_ascii(ext, ".csv")) {
        return Format::csv;
    }
    if (iequals_ascii(ext, ".tsv")) {
        return Format::tsv;
    }
    if (iequals_ascii(ext, ".rtf")) {
        return Format::rtf;
    }
    if (iequals_ascii(ext, ".odt")) {
        return Format::odt;
    }
    if (iequals_ascii(ext, ".ods")) {
        return Format::ods;
    }
    if (iequals_ascii(ext, ".odp")) {
        return Format::odp;
    }
    if (iequals_ascii(ext, ".docx")) {
        return Format::docx;
    }
    if (iequals_ascii(ext, ".xlsx")) {
        return Format::xlsx;
    }
    if (iequals_ascii(ext, ".pptx")) {
        return Format::pptx;
    }
    if (iequals_ascii(ext, ".epub")) {
        return Format::epub;
    }
    return Format::none;
}

bool handles(std::string_view name, std::string_view mime) noexcept {
    return detect(name, mime) != Format::none;
}

nordend::text::Loaded read_format(int fd, Format format, const nordend::text::Limits& limits) {
    switch (format) {
        case Format::csv:
            return read_csv(fd, false, limits);
        case Format::tsv:
            return read_csv(fd, true, limits);
        case Format::rtf:
            return read_rtf(fd, limits);
        case Format::odt:
            return read_zip_document(fd, "odt", limits);
        case Format::ods:
            return read_zip_document(fd, "ods", limits);
        case Format::odp:
            return read_zip_document(fd, "odp", limits);
        case Format::docx:
            return read_zip_document(fd, "docx", limits);
        case Format::xlsx:
            return read_zip_document(fd, "xlsx", limits);
        case Format::pptx:
            return read_zip_document(fd, "pptx", limits);
        case Format::epub:
            return read_zip_document(fd, "epub", limits);
        case Format::none:
            break;
    }
    return {.failure = nordend::text::Failure::unreadable,
            .detail = core::translatable("the file could not be read"),
            .text = {}};
}

nordend::text::Loaded read(int fd, std::string_view name, std::string_view mime,
                           const nordend::text::Limits& limits) {
    return read_format(fd, detect(name, mime), limits);
}

nordend::text::Loaded load(const nordend::text::LoadRequest& request) {
    const int fd = ::open(request.path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return {.failure = nordend::text::Failure::unreadable,
                .detail = std::error_code{errno, std::generic_category()}.message(),
                .text = {}};
    }
    nordend::text::Loaded loaded =
        read(fd, request.path.filename().string(), request.mime, request.limits);
    ::close(fd);
    return loaded;
}

}  // namespace nordend::formats::document
