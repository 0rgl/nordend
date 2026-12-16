#pragma once

#include <cstddef>

namespace nordend::platform::dbus {

// The specification's maxima.
inline constexpr std::size_t kMaxMessageBytes = std::size_t{1} << 27U;  // 128 MiB
inline constexpr std::size_t kMaxArrayBytes = std::size_t{1} << 26U;    // 64 MiB
inline constexpr std::size_t kMaxSignatureBytes = 255;
inline constexpr std::size_t kMaxNameBytes = 255;
inline constexpr int kMaxArrayDepth = 32;   // in one signature
inline constexpr int kMaxStructDepth = 32;  // in one signature
inline constexpr int kMaxDepth = 64;        // arrays, structs and variants of a value together

// What a message may hold, at most. Values above the specification's maxima count as those.
// Nordend's largest message is udisks2's GetManagedObjects answer, every block device with all its
// properties: hundreds of kilobytes on a machine with many disks. A FileChooser or FileManager1
// list of URIs needs about 100 bytes a file, so 16 MiB is over 100 000 files. Only udisks2's
// LoopSetup sends a descriptor, one.
struct Limits {
    std::size_t max_message_bytes{std::size_t{16} << 20U};
    std::size_t max_array_bytes{std::size_t{16} << 20U};
    std::size_t max_fds{16};
};

}  // namespace nordend::platform::dbus
