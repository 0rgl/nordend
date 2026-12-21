#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>

namespace nordend::ui {

enum class Mipmaps : std::uint8_t { yes, no };

// An RGBA image on the GPU, with optional mipmaps (default) so that it stays smooth when drawn
// smaller. Made from premultiplied pixels, as the renderer blends: filtering then never bleeds the
// color of transparent pixels into the edges (picture::premultiply, on a worker). Requires the GL
// context to be current for construction and destruction, like the Renderer: create textures while
// drawing.
class Texture {
    struct Passkey {
        explicit Passkey() = default;
    };

public:
    // premultiplied_rgba: width * height * 4 bytes, rows top to bottom. max_side overrides the
    // cached GL_MAX_TEXTURE_SIZE when non-zero (passed from Renderer). Mipmaps::no skips
    // glGenerateMipmap and uses GL_LINEAR for minification (for images drawn at most 1:1). Returns
    // nullptr (and logs one warning) when dimensions are zero or exceed the limit,
    // width * height * 4 overflows or does not match premultiplied_rgba.size(), or GL reports an
    // error during upload.
    [[nodiscard]] static std::unique_ptr<Texture> make(
        std::uint32_t width, std::uint32_t height, std::span<const std::uint8_t> premultiplied_rgba,
        std::uint32_t max_side = 0, Mipmaps mipmaps = Mipmaps::yes);

    // True when width > 0, height > 0, width * height * 4 does not overflow size_t, and bytes
    // equals that product.
    [[nodiscard]] static bool valid_rgba_size(std::uint32_t width, std::uint32_t height,
                                              std::size_t bytes) noexcept;

    // Reads GL_MAX_TEXTURE_SIZE from the current GL context and updates the worker snapshot.
    // Call once after a GL context becomes current.
    static std::uint32_t refresh_max_size() noexcept;

    // Updates the cached GL_MAX_TEXTURE_SIZE snapshot directly (e.g. restoring on Offscreen exit).
    static void set_max_size(std::uint32_t limit) noexcept;

    // Snapshot of GL_MAX_TEXTURE_SIZE for workers (0 before a context is active). Thread-safe.
    [[nodiscard]] static std::uint32_t max_size() noexcept;

    // Increments the GL context epoch on context loss so textures created in the dead context
    // are treated as invalid and never call glDeleteTextures in a replacement context.
    static void advance_context_generation() noexcept;

    [[nodiscard]] static std::uint64_t context_generation() noexcept;

    Texture(Passkey key, unsigned id, std::uint32_t width, std::uint32_t height,
            Mipmaps mipmaps = Mipmaps::yes) noexcept;
    ~Texture();

    Texture(const Texture&) = delete;
    Texture& operator=(const Texture&) = delete;
    Texture(Texture&&) = delete;
    Texture& operator=(Texture&&) = delete;

    // Forgets the GL handle without calling glDeleteTextures (used after a graphics reset).
    void abandon() noexcept { id_ = 0; }

    // False once abandoned or after a GL context reset invalidated its context epoch.
    [[nodiscard]] bool valid() const noexcept;

    [[nodiscard]] std::uint32_t width() const noexcept { return width_; }

    [[nodiscard]] std::uint32_t height() const noexcept { return height_; }

    [[nodiscard]] unsigned id() const noexcept { return id_; }

    [[nodiscard]] bool has_mipmaps() const noexcept { return mipmaps_ == Mipmaps::yes; }

    // Unique in the process, unlike id(), which GL hands out again once a texture is gone.
    [[nodiscard]] std::uint64_t serial() const noexcept { return serial_; }

    // GPU memory: base image, plus about 1/3 when mipmaps were generated.
    [[nodiscard]] std::size_t bytes() const noexcept;

private:
    unsigned id_{0};
    Mipmaps mipmaps_{Mipmaps::yes};
    std::uint64_t serial_;
    std::uint64_t generation_;
    std::uint32_t width_;
    std::uint32_t height_;
};

}  // namespace nordend::ui
