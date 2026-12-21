#pragma once

#include <GLES3/gl3.h>
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>

#include "nordend/core/log.hpp"

namespace nordend::ui {

// An atlas starts small and grows once, the first time it fills up.
inline constexpr std::int32_t kAtlasStartSize = 1024;
inline constexpr std::int32_t kAtlasMaxSize = 2048;
inline constexpr std::int32_t kAtlasPadding = 1;  // keeps linear filtering from bleeding neighbours

// One texture packed with glyph bitmaps in shelves (rows of the height of their tallest glyph).
class GlyphAtlas {
public:
    GlyphAtlas(GLint internal_format, GLenum format, std::size_t texel_bytes,
               std::uint32_t max_texture_size)
        : internal_format_{internal_format},
          format_{format},
          texel_bytes_{texel_bytes},
          max_size_{clamp_max_size(max_texture_size)},
          start_size_{std::min(kAtlasStartSize, max_size_)} {
        glGenTextures(1, &texture_);
        if (texture_ != 0) {
            glBindTexture(GL_TEXTURE_2D, texture_);
            if (start_size_ > 0) {
                allocate(start_size_);
            }
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        }
    }

    ~GlyphAtlas() {
        total_bytes.fetch_sub(bytes(), std::memory_order_relaxed);
        if (texture_ != 0) {
            glDeleteTextures(1, &texture_);
        }
    }

    // Forgets the GL texture handle without glDeleteTextures (after a graphics reset) while
    // keeping total_bytes accounting accurate.
    void abandon() noexcept {
        total_bytes.fetch_sub(bytes(), std::memory_order_relaxed);
        texture_ = 0;
        size_ = 0;
        cursor_x_ = 0;
        cursor_y_ = 0;
        shelf_height_ = 0;
        oom_logged_ = false;
    }

    GlyphAtlas(const GlyphAtlas&) = delete;
    GlyphAtlas& operator=(const GlyphAtlas&) = delete;
    GlyphAtlas(GlyphAtlas&&) = delete;
    GlyphAtlas& operator=(GlyphAtlas&&) = delete;

    [[nodiscard]] GLuint texture() const noexcept { return texture_; }

    [[nodiscard]] std::int32_t size() const noexcept { return size_; }

    [[nodiscard]] std::int32_t max_size() const noexcept { return max_size_; }

    [[nodiscard]] std::int32_t start_size() const noexcept { return start_size_; }

    [[nodiscard]] static std::size_t total_bytes_used() noexcept {
        return total_bytes.load(std::memory_order_relaxed);
    }

    // True when a bitmap of width x height can fit in an empty atlas at max_size_ and pixel_bytes
    // covers width * height * texel_bytes_ without overflow.
    [[nodiscard]] bool fits_bitmap(std::int32_t width, std::int32_t height,
                                   std::size_t pixel_bytes) const noexcept {
        if (width <= 0 || height <= 0 || max_size_ <= kAtlasPadding) {
            return false;
        }
        if (width > max_size_ - kAtlasPadding || height > max_size_ - kAtlasPadding) {
            return false;
        }
        constexpr std::size_t max_size = std::numeric_limits<std::size_t>::max();
        const auto w = static_cast<std::size_t>(width);
        const auto h = static_cast<std::size_t>(height);
        return texel_bytes_ != 0 && w <= max_size / texel_bytes_ &&
               h <= max_size / (w * texel_bytes_) && pixel_bytes >= w * texel_bytes_ * h;
    }

    // Uploads the bitmap and returns its top-left texel, or false when the dimensions/buffer are
    // invalid or the atlas is full. Leaves cursor state untouched on failure.
    bool insert(std::int32_t width, std::int32_t height, const std::uint8_t* pixels,
                std::size_t pixel_bytes, std::int32_t& out_x, std::int32_t& out_y) {
        if (pixels == nullptr || size_ <= kAtlasPadding ||
            !fits_bitmap(width, height, pixel_bytes)) {
            return false;
        }
        if (width > size_ - kAtlasPadding || height > size_ - kAtlasPadding) {
            return false;
        }
        std::int32_t next_x = cursor_x_;
        std::int32_t next_y = cursor_y_;
        std::int32_t next_shelf = shelf_height_;
        if (width > size_ - kAtlasPadding - next_x) {
            next_x = 0;
            next_y += next_shelf + kAtlasPadding;
            next_shelf = 0;
        }
        if (next_y > size_ - kAtlasPadding || height > size_ - kAtlasPadding - next_y) {
            return false;
        }
        out_x = next_x;
        out_y = next_y;
        glBindTexture(GL_TEXTURE_2D, texture_);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glTexSubImage2D(GL_TEXTURE_2D, 0, out_x, out_y, width, height, format_, GL_UNSIGNED_BYTE,
                        pixels);
        cursor_x_ = next_x + width + kAtlasPadding;
        cursor_y_ = next_y;
        shelf_height_ = std::max(next_shelf, height);
        return true;
    }

    // Empty again; one still at its start size grows once (its glyphs are gone either way), and
    // stays as it was when the GPU has no memory for the larger one.
    void clear() {
        cursor_x_ = 0;
        cursor_y_ = 0;
        shelf_height_ = 0;
        if (size_ < max_size_ && !allocate(max_size_)) {
            if (!oom_logged_) {
                oom_logged_ = true;
                log::warn("glyph atlas: no GPU memory to grow to {0}x{0}", max_size_);
            }
            if (start_size_ <= 0 || !allocate(start_size_)) {
                total_bytes.fetch_sub(bytes(), std::memory_order_relaxed);
                size_ = 0;
            }
        }
    }

private:
    [[nodiscard]] static std::int32_t clamp_max_size(std::uint32_t max_texture_size) noexcept {
        return static_cast<std::int32_t>(
            std::min<std::uint32_t>(max_texture_size, static_cast<std::uint32_t>(kAtlasMaxSize)));
    }

    [[nodiscard]] std::size_t bytes() const noexcept {
        return static_cast<std::size_t>(size_) * static_cast<std::size_t>(size_) * texel_bytes_;
    }

    // False when the size is invalid or GL reports an error (e.g. GL_OUT_OF_MEMORY).
    bool allocate(std::int32_t size) {
        if (texture_ == 0 || size <= 0 || size > max_size_) {
            return false;
        }
        glBindTexture(GL_TEXTURE_2D, texture_);
        glTexImage2D(GL_TEXTURE_2D, 0, internal_format_, size, size, 0, format_, GL_UNSIGNED_BYTE,
                     nullptr);
        static constexpr int kMaxGlErrorDrains = 64;
        GLenum error = GL_NO_ERROR;
        for (int i = 0; i < kMaxGlErrorDrains; ++i) {
            const GLenum err = glGetError();
            if (err == GL_NO_ERROR) {
                break;
            }
            if (error == GL_NO_ERROR || err == GL_OUT_OF_MEMORY) {
                error = err;
            }
        }
        if (error != GL_NO_ERROR) {
            return false;
        }
        total_bytes.fetch_sub(bytes(), std::memory_order_relaxed);
        size_ = size;
        total_bytes.fetch_add(bytes(), std::memory_order_relaxed);
        oom_logged_ = false;
        return true;
    }

    static inline std::atomic<std::size_t> total_bytes{0};

    GLuint texture_{0};
    GLint internal_format_;
    GLenum format_;
    std::size_t texel_bytes_;
    std::int32_t max_size_{0};
    std::int32_t start_size_{0};
    std::int32_t size_{0};
    std::int32_t cursor_x_{0};
    std::int32_t cursor_y_{0};
    std::int32_t shelf_height_{0};
    bool oom_logged_{false};
};

}  // namespace nordend::ui
