// Fuzzes the HEIF family the way nordend-heif runs it: the bytes in a memfd, a picture and a
// photo's information.
#include <cstddef>
#include <cstdint>
#include <sys/mman.h>
#include <unistd.h>

#include "nordend/formats/heif/heif.hpp"

extern "C" int LLVMFuzzerInitialize(int* /*argc*/, char*** /*argv*/) {
    nordend::formats::heif::load_decoders();
    return 0;
}

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    const int fd = ::memfd_create("fuzz", MFD_CLOEXEC);
    if (fd < 0) {
        return 0;
    }
    if (::write(fd, data, size) == static_cast<ssize_t>(size)) {
        static_cast<void>(nordend::formats::heif::load(fd, 256, 256));
        static_cast<void>(nordend::formats::heif::read_photo_info(fd));
    }
    ::close(fd);
    return 0;
}
