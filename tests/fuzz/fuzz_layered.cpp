// Fuzzes layered picture loading (.kra, .krz, .ora) through a memfd across thumbnail and
// Quick Look target sizes.
#include <array>
#include <cstddef>
#include <cstdint>
#include <sys/mman.h>
#include <unistd.h>

#include "nordend/formats/image/load.hpp"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    if (size < 2) {
        return 0;
    }
    static constexpr std::array<std::uint32_t, 4> kSides{0, 64, 256, 1024};
    const std::uint32_t side = kSides.at(data[0] & 3U);
    const int fd = ::memfd_create("fuzz-layered", MFD_CLOEXEC);
    if (fd < 0) {
        return 0;
    }
    if (::write(fd, data + 1, size - 1) == static_cast<ssize_t>(size - 1)) {
        static_cast<void>(nordend::formats::image::load(fd, side, side));
    }
    ::close(fd);
    return 0;
}
