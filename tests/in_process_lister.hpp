#pragma once

#include <fcntl.h>
#include <filesystem>
#include <unistd.h>

#include "nordend/archive/archive.hpp"
#include "nordend/formats/archive/archive.hpp"

// The lister tests use unless they set their own: archives are read here, not in a helper.
inline nordend::archive::Listing list_in_process(const std::filesystem::path& path,
                                                 const nordend::archive::Limits& limits,
                                                 const nordend::archive::Stopped& /*stopped*/) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return {.format = nordend::archive::Format::unknown,
                .failure = nordend::archive::Failure::unreadable,
                .detail = "it could not be opened",
                .entries = {}};
    }
    nordend::archive::Listing listing = nordend::formats::archive::list(fd, limits);
    ::close(fd);
    return listing;
}
