#include <utility>

#include "nordend/core/i18n.hpp"
#include "nordend/core/log.hpp"
#include "nordend/engines/engines.hpp"
#include "nordend/picture/load.hpp"
#include "nordend/preview/preview.hpp"

namespace nordend::preview {
namespace {

// What an engine shows as a picture (images, camera raw files from their embedded previews),
// fitted to the area.
class ImageProvider final : public Provider {
public:
    [[nodiscard]] Kind kind() const override { return Kind::image; }

    [[nodiscard]] bool can_handle(const fs::MimeDatabase& mime, fs::MimeId type) const override {
        const engines::Family* family = engines::installed()->find(mime, type);
        return family != nullptr && family->shows == engines::Shows::picture;
    }

    [[nodiscard]] Content load(const Request& request,
                               const core::CancelToken& cancel) const override {
        picture::Loaded loaded =
            picture::load_picture({.path = request.path,
                                   .max_width = request.width,
                                   .max_height = request.height,
                                   .font = is_font(request.mime),
                                   .jumps_queue = request.shown,
                                   .stopped = [&cancel] { return cancel.cancelled(); },
                                   .mime = request.mime});
        if (loaded.failure != picture::Failure::none) {
            log::debug("preview: {}: {} ({})", request.path.string(), loaded.error(),
                       loaded.detail);
        }
        return loaded;
    }
};

// What an engine shows as text (the text/plain family: source code, configuration, XML,
// JSON...). A file that turns out to be binary, or that cannot be read, gets the information
// card.
class TextProvider final : public Provider {
public:
    [[nodiscard]] Kind kind() const override { return Kind::text; }

    [[nodiscard]] bool can_handle(const fs::MimeDatabase& mime, fs::MimeId type) const override {
        const engines::Family* family = engines::installed()->find(mime, type);
        return family != nullptr && family->shows == engines::Shows::text;
    }

    [[nodiscard]] Content load(const Request& request,
                               const core::CancelToken& cancel) const override {
        // A log's newest lines are at its end: read from there.
        text::Loaded loaded =
            text::load_text({.path = request.path,
                             .mime = request.mime,
                             .limits = {.tail = request.mime == "text/x-log", .markdown = true}});
        if (loaded.failure == text::Failure::none) {
            resolve_headings(loaded.text);
            return std::move(loaded.text);
        }
        if (!loaded.detail.empty()) {
            log::debug("preview: {}: {}", request.path.string(), loaded.detail);
        }
        Info info = read_info(request.path, cancel);
        if (info.error.empty() && loaded.failure != text::Failure::binary) {
            info.error = loaded.detail;
        }
        return info;
    }
};

// An archive the base engine reads (zip, tar, tar.gz, .gz): what it holds, and its first entries.
class ArchiveProvider final : public Provider {
public:
    [[nodiscard]] Kind kind() const override { return Kind::archive; }

    [[nodiscard]] bool can_handle(const fs::MimeDatabase& mime, fs::MimeId type) const override {
        const engines::Family* family = engines::installed()->find(mime, type);
        return family != nullptr && family->shows == engines::Shows::archive;
    }

    [[nodiscard]] Content load(const Request& request,
                               const core::CancelToken& cancel) const override {
        return read_archive(request.path, request.types, kArchiveTopEntries, cancel);
    }
};

// A PDF document's metadata (pages, title, author, dates, version, encryption).
class PdfProvider final : public Provider {
public:
    [[nodiscard]] Kind kind() const override { return Kind::pdf; }

    [[nodiscard]] bool can_handle(const fs::MimeDatabase& mime, fs::MimeId type) const override {
        const engines::Family* family = engines::installed()->find(mime, type);
        return family != nullptr && family->shows == engines::Shows::pdf;
    }

    [[nodiscard]] Content load(const Request& request,
                               const core::CancelToken& /*cancel*/) const override {
        return text::load_pdf_info(request.path);
    }
};

// Everything else: the information card.
class InfoProvider final : public Provider {
public:
    [[nodiscard]] Kind kind() const override { return Kind::info; }

    [[nodiscard]] bool can_handle(const fs::MimeDatabase& /*mime*/,
                                  fs::MimeId /*type*/) const override {
        return true;
    }

    [[nodiscard]] Content load(const Request& request,
                               const core::CancelToken& cancel) const override {
        return read_info(request.path, cancel);
    }
};

}  // namespace

void resolve_headings(Text& text) {
    if (text.headings.empty()) {
        return;
    }
    const bool coloured = text.spans.size() == text.lines.size();
    for (const text::PlaceholderHeading& heading : text.headings) {
        if (heading.line >= text.lines.size()) {
            continue;
        }
        std::string title;
        switch (heading.kind) {
            case text::HeadingKind::slide:
                // TRANSLATORS: heading of an unnamed slide; {} is its number
                title = core::trf("Slide {}", heading.number);
                break;
            case text::HeadingKind::sheet:
                // TRANSLATORS: heading of an unnamed sheet; {} is its number
                title = core::trf("Sheet {}", heading.number);
                break;
        }
        if (title.empty()) {
            continue;
        }
        if (coloured) {
            text.spans[heading.line] = {{.start = 0,
                                         .length = static_cast<std::uint32_t>(title.size()),
                                         .style = text::Style::function}};
        }
        text.lines[heading.line] = std::move(title);
    }
    text.headings.clear();
}

const Provider& provider_for(const fs::MimeDatabase& mime, fs::MimeId type) {
    static const ImageProvider kImage;
    static const TextProvider kText;
    static const PdfProvider kPdf;
    static const ArchiveProvider kArchive;
    static const InfoProvider kInfo;
    if (kImage.can_handle(mime, type)) {
        return kImage;
    }
    if (kText.can_handle(mime, type)) {
        return kText;
    }
    if (kPdf.can_handle(mime, type)) {
        return kPdf;
    }
    if (kArchive.can_handle(mime, type)) {
        return kArchive;
    }
    return kInfo;
}

}  // namespace nordend::preview
