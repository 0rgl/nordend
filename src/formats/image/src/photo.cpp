#include "nordend/formats/image/photo.hpp"

#include <fcntl.h>
#include <optional>
#include <unistd.h>

#include "camera/info.hpp"
#include "fd_file.hpp"

namespace nordend::formats::image {

PhotoInfo read_photo_info(const std::filesystem::path& path) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return {};
    }
    PhotoInfo info = read_photo_info(fd);
    ::close(fd);
    return info;
}

PhotoInfo read_photo_info(int fd) {
    // No rating: Nordend's own comes with ROADMAP 6; editors' sidecars are a plugin's (decided
    // with the author, 2026-11-08).
    if (const std::optional<detail::FdFile> file = detail::FdFile::of(fd)) {
        return camera::read_info(*file);
    }
    return {};
}

PhotoInfo read_exif(std::span<const std::uint8_t> exif) { return camera::read_exif(exif); }

}  // namespace nordend::formats::image
