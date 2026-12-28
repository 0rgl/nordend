#include <cstddef>
#include <cstdint>
#include <sys/mman.h>
#include <unistd.h>

#include "nordend/formats/font.hpp"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    const int fd = ::memfd_create("fuzz", MFD_CLOEXEC);
    if (fd < 0) {
        return 0;
    }
    if (::write(fd, data, size) == static_cast<ssize_t>(size)) {
        static_cast<void>(nordend::formats::font_specimen(fd, 256, 256));
    }
    ::close(fd);
    return 0;
}
