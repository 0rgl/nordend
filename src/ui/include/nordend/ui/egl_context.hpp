#pragma once

#include <EGL/egl.h>

#include "nordend/ui/display.hpp"

namespace nordend::ui {

// EGL display, config and OpenGL ES 3.0 context shared by every window of the app.
// Throws std::runtime_error if EGL or a suitable config/context is unavailable.
// Must not outlive the Display. Not copyable or movable.
class EglContext {
public:
    explicit EglContext(const Display& display);
    ~EglContext();

    EglContext(const EglContext&) = delete;
    EglContext& operator=(const EglContext&) = delete;
    EglContext(EglContext&&) = delete;
    EglContext& operator=(EglContext&&) = delete;

    [[nodiscard]] EGLDisplay display() const noexcept { return display_; }

    [[nodiscard]] EGLConfig config() const noexcept { return config_; }

    [[nodiscard]] EGLContext context() const noexcept { return context_; }

    // True when EGL created the context with robust buffer access and LOSE_CONTEXT_ON_RESET.
    [[nodiscard]] bool robust() const noexcept { return robust_; }

    // Destroys the current EGL context and creates a fresh one on the same display and config
    // after a graphics reset. Returns false if EGL cannot create a replacement context.
    [[nodiscard]] bool recreate();

    // eglSwapBuffersWithDamageKHR (or EXT): rects as x, y from the bottom, width, height. Null
    // when the driver has neither.
    using SwapWithDamage = EGLBoolean (*)(EGLDisplay, EGLSurface, const EGLint*, EGLint);

    [[nodiscard]] SwapWithDamage swap_with_damage() const noexcept { return swap_with_damage_; }

private:
    EGLDisplay display_;
    EGLConfig config_{nullptr};
    EGLContext context_{EGL_NO_CONTEXT};
    EGLint major_{0};
    EGLint minor_{0};
    bool robust_{false};
    SwapWithDamage swap_with_damage_{nullptr};
};

}  // namespace nordend::ui
