#pragma once

#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <cstdint>
#include <functional>

namespace nordend::ui {

// OpenGL ES 3.0 without a compositor: a surfaceless EGL context (EGL_MESA_platform_surfaceless)
// made current, drawing into a framebuffer object of width × height pixels. The snapshot tool and
// the tests that draw use it: nothing reaches the user's screen. Throws std::runtime_error when
// the platform has none.
//
// Not copyable or movable.
class Offscreen {
public:
    Offscreen(std::int32_t width, std::int32_t height);
    ~Offscreen();

    Offscreen(const Offscreen&) = delete;
    Offscreen& operator=(const Offscreen&) = delete;
    Offscreen(Offscreen&&) = delete;
    Offscreen& operator=(Offscreen&&) = delete;

    [[nodiscard]] std::uint32_t max_texture_size() const noexcept { return max_texture_size_; }

    // True when the surfaceless EGL context was created with robustness enabled.
    [[nodiscard]] bool robust() const noexcept { return robust_; }

    // Queries glGetGraphicsResetStatus (or the test override, if set); GL_NO_ERROR on a healthy
    // or non-robust context.
    [[nodiscard]] GLenum graphics_reset_status() const;

    // Test hook: overrides graphics_reset_status() when non-empty.
    void set_reset_status_override(std::function<GLenum()> status);

    // Simulates recovery after a graphics reset: forgets old FBO/RBO handles without glDelete*,
    // advances ui::Texture's context generation, destroys the old EGL context and builds a fresh
    // one with a new FBO.
    [[nodiscard]] bool recreate();

private:
    bool init_framebuffer();

    using GetGraphicsResetStatus = GLenum (*)();

    std::int32_t width_;
    std::int32_t height_;
    EGLDisplay display_;
    EGLContext context_{EGL_NO_CONTEXT};
    EGLint major_{0};
    EGLint minor_{0};
    bool robust_{false};
    GetGraphicsResetStatus get_reset_status_{nullptr};
    std::function<GLenum()> reset_status_override_;
    GLuint color_{0};
    GLuint fbo_{0};
    std::uint32_t previous_max_texture_size_{0};
    std::uint32_t max_texture_size_{0};
};

}  // namespace nordend::ui
