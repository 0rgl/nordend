#pragma once

// What the engines' programs share (nordend-preview, nordend-heif): started by Nordend with a
// socket on descriptor 3, they warm up, close their cage, and answer each request from a process of
// its own, forked from one that reads no file. An engine brings what it answers.

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

#include "nordend/picture/load.hpp"
#include "nordend/picture/photo_info.hpp"
#include "protocol.hpp"

namespace nordend::isolate {

// One request answered on socket; false when it is not one. traced: the helper's pid, to write
// where a picture's time went on stderr (NORDEND_LOG=trace); 0 when not tracing.
using Answer = bool (*)(int socket, const protocol::Packet& packet, int traced);

struct Engine {
    // Before the cage closes: whatever the libraries load on first use is loaded now.
    void (*warm_up)();
    Answer answer;
    // The requests the helper reads itself, each going on from the last (an archive's entries),
    // and what it lets go of a second after them. nullptr: every file in a process of its own.
    bool (*keeps)(const protocol::Packet& packet){nullptr};
    void (*forget)(){nullptr};
    bool threads{false};  // allow worker threads in the per-file cage
};

// The program itself: it leaves after --idle-ms without work (a goodbye first), or when Nordend
// closes the socket. Its exit status.
[[nodiscard]] int serve(int argc, char** argv, const Engine& engine);

// A memfd holding bytes, sealed so that neither side can change its size; -1 on an error.
[[nodiscard]] int sealed_memfd(const char* name, std::span<const std::byte> bytes);

using MakePicture = picture::Loaded (*)(int fd, std::uint32_t max_width, std::uint32_t max_height);
using ReadInfo = picture::PhotoInfo (*)(int fd);

void answer_picture(int socket, int file, const protocol::Request& request, MakePicture make,
                    int traced);
void answer_photo_info(int socket, const picture::PhotoInfo& info);

// Each of the program's warm-up pictures made once, from a memfd, and the information of the one
// named photo.
void warm_up_pictures(MakePicture make, ReadInfo info, std::string_view photo);

}  // namespace nordend::isolate
