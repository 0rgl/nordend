#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include "nordend/fs/measure.hpp"
#include "nordend/picture/load.hpp"
#include "nordend/preview/preview.hpp"

namespace nordend::preview {
namespace {

constexpr std::uintmax_t kMostTarGzBytes = std::uintmax_t{3} << 30;

// Listed by itself when selected: not on a network share, and not a large tar.gz, which is
// inflated whole to be listed.
bool listed_at_once(const std::filesystem::path& path, std::string_view mime) {
    if (mime == "application/x-compressed-tar") {
        std::error_code error;
        const std::uintmax_t size = std::filesystem::file_size(path, error);
        if (!error && size > kMostTarGzBytes) {
            return false;
        }
    }
    return !fs::is_remote(path);
}

}  // namespace

Summary summarize(const std::filesystem::path& path, std::string_view mime, Kind kind,
                  const std::shared_ptr<const fs::MimeDatabase>& types,
                  const core::CancelToken& cancel) {
    Summary summary;
    summary.info = read_info(path, cancel);
    if (kind == Kind::image) {
        summary.photo = picture::load_photo_info(path, mime);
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
        if (listed_at_once(path, mime)) {
            summary.archive = read_archive(path, types, 0, cancel);
        }
    } else if (kind == Kind::pdf) {
        summary.pdf = text::load_pdf_info(path);
    }
    return summary;
}

}  // namespace nordend::preview
