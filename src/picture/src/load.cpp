#include "nordend/picture/load.hpp"

#include <mutex>
#include <utility>

#include "nordend/core/i18n.hpp"

namespace nordend::picture {

std::string_view failure_message(Failure failure) noexcept {
    switch (failure) {
        case Failure::none:
            return {};
        case Failure::unknown_format:
            return core::translatable("Nordend can't show this kind of file");
        case Failure::no_readable_preview:
            return core::translatable("No preview Nordend can show in this file");
        case Failure::too_large:
            return core::translatable("This image is too large to show");
        case Failure::damaged:
            return core::translatable("This image looks damaged");
        case Failure::unreadable:
            return core::translatable("This file can't be read");
        case Failure::unavailable:
            return core::translatable("Preview unavailable");
        case Failure::no_hevc_decoder:
            return core::translatable(
                "Install libheif's HEVC decoder (libde265) to see this photo");
        case Failure::no_av1_decoder:
            return core::translatable(
                "Install libheif's AV1 decoder (dav1d or aom) to see this picture");
    }
    return {};
}

namespace {
std::mutex loader_mutex;
Loader current_loader;  // NOLINT(cppcoreguidelines-avoid-non-const-global-variables): set once
}  // namespace

void set_loader(Loader loader) {
    const std::scoped_lock lock{loader_mutex};
    current_loader = std::move(loader);
}

Loaded load_picture(const LoadRequest& request) {
    Loader loader;
    {
        const std::scoped_lock lock{loader_mutex};
        loader = current_loader;
    }
    if (!loader) {
        Loaded none;
        none.failure = Failure::unavailable;
        none.detail = "no picture loader";
        return none;
    }
    return loader(request);
}

namespace {
std::mutex info_loader_mutex;
InfoLoader current_info_loader;  // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)
}  // namespace

void set_info_loader(InfoLoader loader) {
    const std::scoped_lock lock{info_loader_mutex};
    current_info_loader = std::move(loader);
}

PhotoInfo load_photo_info(const std::filesystem::path& path, std::string_view mime) {
    InfoLoader loader;
    {
        const std::scoped_lock lock{info_loader_mutex};
        loader = current_info_loader;
    }
    return loader ? loader(path, mime) : PhotoInfo{};
}

}  // namespace nordend::picture
