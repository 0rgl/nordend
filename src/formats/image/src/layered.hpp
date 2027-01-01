#pragma once

#include <cstdint>
#include <span>

#include "nordend/formats/image/decode.hpp"
#include "nordend/formats/image/load.hpp"

namespace nordend::formats::image::detail {

// Cap on the unpacked PNG inside a .kra/.krz/.ora ZIP (guards against ZIP bombs).
inline constexpr std::uint64_t kMaxLayeredPngBytes = std::uint64_t{128} * 1024 * 1024;

[[nodiscard]] bool is_layered_container(std::span<const std::uint8_t> head) noexcept;

// Reads the embedded PNG from a .kra, .krz or .ora ZIP and fills result's size/preview metadata.
[[nodiscard]] Decoded decode_layered(int fd, std::uint32_t max_width, std::uint32_t max_height,
                                     Loaded& result);

}  // namespace nordend::formats::image::detail
