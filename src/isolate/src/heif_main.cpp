// nordend-heif: the optional engine for HEIC and AVIF photos (data/engines/heif.toml), with
// libheif. Started by Nordend with a socket on descriptor 3, never by hand; serve.hpp says how it
// lives. A program of its own: libheif and its decoders are loaded for these files only.

#include <cstring>

#include "nordend/formats/heif/heif.hpp"
#include "protocol.hpp"
#include "serve.hpp"

namespace heif = nordend::formats::heif;
namespace isolate = nordend::isolate;
namespace protocol = nordend::isolate::protocol;

namespace {

nordend::picture::Loaded load_single(int fd, std::uint32_t max_width, std::uint32_t max_height) {
    return heif::load(fd, max_width, max_height, false);
}

nordend::picture::Loaded load_parallel(int fd, std::uint32_t max_width, std::uint32_t max_height) {
    return heif::load(fd, max_width, max_height, true);
}

bool answer(int socket, const protocol::Packet& packet, int traced) {
    protocol::Request request;
    const int file = packet.fds[0];
    if (packet.length != sizeof(request) || file < 0) {
        return false;  // not Nordend talking
    }
    std::memcpy(&request, packet.bytes.data(), sizeof(request));
    if (request.magic != protocol::kRequestMagic) {
        return false;
    }
    if (request.kind == protocol::Kind::photo_info) {
        isolate::answer_photo_info(socket, heif::read_photo_info(file));
        return true;
    }
    if (request.kind == protocol::Kind::picture) {
        const bool parallel = (request.flags & protocol::kFlagJumpsQueue) != 0;
        isolate::answer_picture(socket, file, request, parallel ? load_parallel : load_single,
                                traced);
        return true;
    }
    return false;
}

}  // namespace

int main(int argc, char** argv) {
    return isolate::serve(argc, argv,
                          {.warm_up =
                               [] {
                                   heif::load_decoders();
                                   isolate::warm_up_pictures(load_parallel, heif::read_photo_info,
                                                             "shot.heic");
                               },
                           .answer = answer,
                           .threads = true});
}
