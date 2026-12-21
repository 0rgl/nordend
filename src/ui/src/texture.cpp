#include "nordend/ui/texture.hpp"

#include <GLES3/gl3.h>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <span>

#include "nordend/core/log.hpp"

namespace nordend::ui {
namespace {

std::atomic<std::uint64_t> g_next_serial{1};
std::atomic<std::uint64_t> g_context_generation{1};
std::atomic<std::uint32_t> g_max_texture_size{0};

constexpr std::size_t kChannels = 4;

bool rgba_byte_count(std::uint32_t width, std::uint32_t height, std::size_t& out) noexcept {
    if (width == 0 || height == 0) {
        return false;
    }
    constexpr std::size_t max_size = std::numeric_limits<std::size_t>::max();
    const auto w = static_cast<std::size_t>(width);
    const auto h = static_cast<std::size_t>(height);
    if (w > max_size / kChannels) {
        return false;
    }
    const std::size_t row = w * kChannels;
    if (h > max_size / row) {
        return false;
    }
    out = row * h;
    return true;
}

constexpr int kMaxGlErrorDrains = 64;

GLenum drain_gl_errors() noexcept {
    GLenum reported = GL_NO_ERROR;
    for (int i = 0; i < kMaxGlErrorDrains; ++i) {
        const GLenum err = glGetError();
        if (err == GL_NO_ERROR) {
            break;
        }
        if (reported == GL_NO_ERROR || err == GL_OUT_OF_MEMORY) {
            reported = err;
        }
    }
    return reported;
}

}  // namespace

bool Texture::valid_rgba_size(std::uint32_t width, std::uint32_t height,
                              std::size_t bytes) noexcept {
    std::size_t expected = 0;
    return rgba_byte_count(width, height, expected) && bytes == expected;
}

std::uint32_t Texture::refresh_max_size() noexcept {
    GLint value = 0;
    glGetIntegerv(GL_MAX_TEXTURE_SIZE, &value);
    const std::uint32_t limit = value > 0 ? static_cast<std::uint32_t>(value) : 0U;
    g_max_texture_size.store(limit, std::memory_order_relaxed);
    return limit;
}

void Texture::set_max_size(std::uint32_t limit) noexcept {
    g_max_texture_size.store(limit, std::memory_order_relaxed);
}

std::uint32_t Texture::max_size() noexcept {
    return g_max_texture_size.load(std::memory_order_relaxed);
}

void Texture::advance_context_generation() noexcept {
    g_context_generation.fetch_add(1, std::memory_order_relaxed);
}

std::uint64_t Texture::context_generation() noexcept {
    return g_context_generation.load(std::memory_order_relaxed);
}

bool Texture::valid() const noexcept { return id_ != 0 && generation_ == context_generation(); }

std::unique_ptr<Texture> Texture::make(std::uint32_t width, std::uint32_t height,
                                       std::span<const std::uint8_t> premultiplied_rgba,
                                       std::uint32_t max_side, Mipmaps mipmaps) {
    if (width == 0 || height == 0) {
        log::warn("texture: refusing {}x{} (empty dimensions)", width, height);
        return nullptr;
    }
    std::size_t expected = 0;
    if (!rgba_byte_count(width, height, expected)) {
        log::warn("texture: refusing {}x{} (byte size overflow)", width, height);
        return nullptr;
    }
    if (premultiplied_rgba.size() != expected) {
        log::warn("texture: refusing {}x{} (got {} bytes, expected {})", width, height,
                  premultiplied_rgba.size(), expected);
        return nullptr;
    }
    if (max_side == 0) {
        max_side = max_size();
        if (max_side == 0) {
            max_side = refresh_max_size();
        }
    }
    if (max_side == 0 || width > max_side || height > max_side) {
        log::warn("texture: refusing {}x{} (exceeds GL_MAX_TEXTURE_SIZE {})", width, height,
                  max_side);
        return nullptr;
    }

    GLuint id = 0;
    glGenTextures(1, &id);
    if (id == 0) {
        log::warn("texture: glGenTextures failed for {}x{}", width, height);
        return nullptr;
    }
    glBindTexture(GL_TEXTURE_2D, id);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, static_cast<GLsizei>(width),
                 static_cast<GLsizei>(height), 0, GL_RGBA, GL_UNSIGNED_BYTE,
                 premultiplied_rgba.data());
    if (mipmaps == Mipmaps::yes) {
        glGenerateMipmap(GL_TEXTURE_2D);
    }
    if (const GLenum error = drain_gl_errors(); error != GL_NO_ERROR) {
        glBindTexture(GL_TEXTURE_2D, 0);
        glDeleteTextures(1, &id);
        if (error == GL_OUT_OF_MEMORY) {
            log::warn("texture: GPU out of memory uploading {}x{}", width, height);
        } else {
            log::warn("texture: GL error 0x{:04x} uploading {}x{}", error, width, height);
        }
        return nullptr;
    }
    const GLint min_filter = mipmaps == Mipmaps::yes ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR;
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, min_filter);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    return std::make_unique<Texture>(Passkey{}, id, width, height, mipmaps);
}

Texture::Texture(Passkey /*key*/, unsigned id, std::uint32_t width, std::uint32_t height,
                 Mipmaps mipmaps) noexcept
    : id_{id},
      mipmaps_{mipmaps},
      serial_{g_next_serial++},
      generation_{context_generation()},
      width_{width},
      height_{height} {}

Texture::~Texture() {
    if (id_ != 0 && generation_ == context_generation()) {
        glDeleteTextures(1, &id_);
    }
}

std::size_t Texture::bytes() const noexcept {
    const std::size_t base = std::size_t{width_} * height_ * 4;
    return mipmaps_ == Mipmaps::yes ? base + (base / 3) : base;
}

}  // namespace nordend::ui
