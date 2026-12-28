#pragma once
#include "nordend/picture/load.hpp"

namespace nordend::formats {
[[nodiscard]] picture::Loaded font_specimen(int fd, std::uint32_t width, std::uint32_t height);
}
