#include <string>
#include <string_view>
#include <utility>

#include "nordend/picture/load.hpp"
#include "nordend/preview/preview.hpp"

namespace nordend::preview {

Summary summarize(const std::filesystem::path& path, std::string_view mime, Kind kind,
                  const std::shared_ptr<const fs::MimeDatabase>& types,
                  const core::CancelToken& cancel) {
    Summary summary;
    summary.info = read_info(path, cancel);
    if (kind == Kind::image) {
        summary.photo = picture::load_photo_info(path);
    } else if (kind == Kind::text) {
        // A few kilobytes are enough for the lines the pane has room for.
        text::Loaded loaded = text::load_text({.path = path,
                                               .mime = std::string{mime},
                                               .limits = {.max_bytes = std::size_t{8} * 1024,
                                                          .max_line_bytes = 256,
                                                          .max_lines = kSummaryLines}});
        if (loaded.failure == text::Failure::none) {
            resolve_headings(loaded.text);
            summary.text = std::move(loaded.text);
        }
    } else if (kind == Kind::archive) {
        summary.archive = read_archive(path, types, 0);
    } else if (kind == Kind::pdf) {
        summary.pdf = text::load_pdf_info(path);
    }
    return summary;
}

}  // namespace nordend::preview
