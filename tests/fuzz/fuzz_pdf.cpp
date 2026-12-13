// Fuzzes the PDF metadata reader (0.16.5) and its IPC payload decoder: byte 0 chooses
// between reading a PDF through a memfd (plus IPC round-trip) and feeding raw bytes directly
// into decode_pdf_info as if from a compromised helper.
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <sys/mman.h>
#include <unistd.h>
#include <vector>

#include "nordend/formats/document/pdf.hpp"
#include "nordend/text/pdf_info.hpp"
#include "protocol.hpp"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    if (size == 0) {
        return 0;
    }
    const std::uint8_t mode = data[0];
    const std::span<const std::uint8_t> body{data + 1, size - 1};
    if ((mode & 1U) != 0U) {
        static_cast<void>(nordend::isolate::protocol::decode_pdf_info(std::as_bytes(body)));
        return 0;
    }
    const int fd = ::memfd_create("fuzz-pdf", MFD_CLOEXEC);
    if (fd < 0) {
        return 0;
    }
    if (::write(fd, body.data(), body.size()) == static_cast<ssize_t>(body.size())) {
        const nordend::text::PdfInfo info = nordend::formats::document::read_pdf_info(fd);
        const std::vector<std::byte> encoded = nordend::isolate::protocol::encode_pdf_info(info);
        const std::optional<nordend::text::PdfInfo> back =
            nordend::isolate::protocol::decode_pdf_info(encoded);
        if (!back) {
            __builtin_trap();
        }
    }
    ::close(fd);
    return 0;
}
