#pragma once

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string_view>
#include <utility>
#include <vector>

#include "nordend/core/log.hpp"

namespace nordend::ui {

// KHR_robustness / EXT_robustness / GLES 3.2 share identical reset status tokens, which are not
// declared by <GLES3/gl3.h>.
inline constexpr GLenum kGuiltyContextReset = 0x8253;
inline constexpr GLenum kInnocentContextReset = 0x8254;
inline constexpr GLenum kUnknownContextReset = 0x8255;

using GetGraphicsResetStatus = GLenum (*)();

struct ContextCreateResult {
    EGLContext context{EGL_NO_CONTEXT};
    bool robust{false};
};

// Whether a space-separated EGL extension list names extension exactly.
[[nodiscard]] inline bool has_egl_extension(const char* list, std::string_view extension) noexcept {
    for (std::string_view rest{list != nullptr ? list : ""}; !rest.empty();) {
        const std::size_t end = std::min(rest.find(' '), rest.size());
        if (rest.substr(0, end) == extension) {
            return true;
        }
        rest.remove_prefix(std::min(end + 1, rest.size()));
    }
    return false;
}

// Whether the current OpenGL ES 3 context advertises extension.
[[nodiscard]] inline bool has_gl_extension(std::string_view extension) noexcept {
    GLint count = 0;
    glGetIntegerv(GL_NUM_EXTENSIONS, &count);
    for (GLint i = 0; i < count; ++i) {
        // glGetStringi returns GLubyte*; cast to char* for exact token comparison.
        const auto* name = reinterpret_cast<const char*>(  // NOLINT
            glGetStringi(GL_EXTENSIONS, static_cast<GLuint>(i)));
        if (name != nullptr && std::string_view{name} == extension) {
            return true;
        }
    }
    return false;
}

// Creates an OpenGL ES 3.0 context, requesting robust buffer access and LOSE_CONTEXT_ON_RESET when
// EGL_EXT_create_context_robustness is advertised. Uses EGL 1.5 core tokens on EGL 1.5+ and
// EGL_EXT_create_context_robustness tokens on EGL 1.4 (EGL_KHR_create_context forbids robustness
// flags on OpenGL ES). Falls back to a plain ES 3.0 context if robust creation fails.
[[nodiscard]] inline ContextCreateResult create_gles3_context(EGLDisplay display, EGLConfig config,
                                                              EGLint major, EGLint minor,
                                                              const char* extensions) {
    if (has_egl_extension(extensions, "EGL_EXT_create_context_robustness")) {
        const bool egl_15 = major > 1 || (major == 1 && minor >= 5);
        // clang-format off
        static constexpr std::array<EGLint, 9> kRobustCoreAttribs{
            EGL_CONTEXT_MAJOR_VERSION, 3,
            EGL_CONTEXT_MINOR_VERSION, 0,
            EGL_CONTEXT_OPENGL_ROBUST_ACCESS, EGL_TRUE,
            EGL_CONTEXT_OPENGL_RESET_NOTIFICATION_STRATEGY, EGL_LOSE_CONTEXT_ON_RESET,
            EGL_NONE};
        static constexpr std::array<EGLint, 9> kRobustExtAttribs{
            EGL_CONTEXT_MAJOR_VERSION, 3,
            EGL_CONTEXT_MINOR_VERSION, 0,
            EGL_CONTEXT_OPENGL_ROBUST_ACCESS_EXT, EGL_TRUE,
            EGL_CONTEXT_OPENGL_RESET_NOTIFICATION_STRATEGY_EXT, EGL_LOSE_CONTEXT_ON_RESET_EXT,
            EGL_NONE};
        // clang-format on
        const EGLint* const attribs = egl_15 ? kRobustCoreAttribs.data() : kRobustExtAttribs.data();
        EGLContext robust_ctx = eglCreateContext(display, config, EGL_NO_CONTEXT, attribs);
        if (robust_ctx != EGL_NO_CONTEXT) {
            return {.context = robust_ctx, .robust = true};
        }
        log::debug("EGL: robust OpenGL ES 3.0 context failed (0x{:04x}), falling back",
                   eglGetError());
    }
    // clang-format off
    static constexpr std::array<EGLint, 5> kPlainAttribs{
        EGL_CONTEXT_MAJOR_VERSION, 3,
        EGL_CONTEXT_MINOR_VERSION, 0,
        EGL_NONE};
    // clang-format on
    return {.context = eglCreateContext(display, config, EGL_NO_CONTEXT, kPlainAttribs.data()),
            .robust = false};
}

// Resolves glGetGraphicsResetStatus on the current context; nullptr when the context is not robust
// or exposes neither GL_KHR_robustness nor GL_EXT_robustness.
[[nodiscard]] inline GetGraphicsResetStatus resolve_reset_status(bool robust) noexcept {
    if (!robust) {
        return nullptr;
    }
    if (has_gl_extension("GL_KHR_robustness")) {
        GetGraphicsResetStatus fn = reinterpret_cast<GetGraphicsResetStatus>(  // NOLINT: EGL's way
            eglGetProcAddress("glGetGraphicsResetStatusKHR"));
        if (fn != nullptr) {
            return fn;
        }
    }
    if (has_gl_extension("GL_EXT_robustness")) {
        return reinterpret_cast<GetGraphicsResetStatus>(  // NOLINT: EGL's own way
            eglGetProcAddress("glGetGraphicsResetStatusEXT"));
    }
    return nullptr;
}

[[nodiscard]] inline const char* reset_status_name(GLenum status) noexcept {
    switch (status) {
        case GL_NO_ERROR:
            return "none";
        case kGuiltyContextReset:
            return "guilty";
        case kInnocentContextReset:
            return "innocent";
        case kUnknownContextReset:
            return "unknown";
        default:
            return "other";
    }
}

// Caps graphics-reset recovery attempts within a sliding window so a persistently failing GPU
// cannot spin an endless recreate loop.
class ResetLimiter {
public:
    using Clock = std::chrono::steady_clock;
    using TimePoint = Clock::time_point;

    static constexpr std::size_t kDefaultMaxAttempts = 3;
    static constexpr std::chrono::seconds kDefaultWindow{10};

    explicit ResetLimiter(std::size_t max_attempts = kDefaultMaxAttempts,
                          std::chrono::milliseconds window = kDefaultWindow)
        : max_attempts_{max_attempts}, window_{window} {
        attempts_.reserve(max_attempts_);
    }

    // Records a recovery attempt at now; false once the window limit would be exceeded.
    [[nodiscard]] bool allow(TimePoint now = Clock::now()) {
        std::erase_if(attempts_, [now, this](TimePoint when) {
            return now >= when && (now - when) >= window_;
        });
        if (attempts_.size() >= max_attempts_) {
            return false;
        }
        attempts_.push_back(now);
        return true;
    }

    [[nodiscard]] std::size_t recent_attempts() const noexcept { return attempts_.size(); }

    [[nodiscard]] std::size_t max_attempts() const noexcept { return max_attempts_; }

    [[nodiscard]] std::chrono::milliseconds window() const noexcept { return window_; }

private:
    std::size_t max_attempts_;
    std::chrono::milliseconds window_;
    std::vector<TimePoint> attempts_;
};

// Coordinates reset logging, rate limiting and recovery/fatal callbacks for both Window and
// offscreen tests.
class ResetRecovery {
public:
    using Clock = ResetLimiter::Clock;
    using TimePoint = ResetLimiter::TimePoint;

    enum class Outcome : std::uint8_t { ok, recovered, fatal };

    explicit ResetRecovery(std::size_t max_attempts = ResetLimiter::kDefaultMaxAttempts,
                           std::chrono::milliseconds window = ResetLimiter::kDefaultWindow)
        : limiter_{max_attempts, window} {}

    template <typename RecoverFn, typename FatalFn>
    Outcome handle(GLenum status, TimePoint now, RecoverFn&& recover, FatalFn&& fatal) {
        if (status == GL_NO_ERROR) {
            return Outcome::ok;
        }
        log::warn("GL: graphics reset detected ({}, 0x{:04x}); recreating context",
                  reset_status_name(status), status);
        if (!limiter_.allow(now)) {
            const auto window_s =
                std::chrono::duration_cast<std::chrono::seconds>(limiter_.window()).count();
            log::error("GL: graphics reset limit exceeded ({} recoveries in {} s); closing",
                       limiter_.max_attempts(), window_s);
            std::forward<FatalFn>(fatal)();
            return Outcome::fatal;
        }
        if (std::forward<RecoverFn>(recover)()) {
            log::info("GL: context recovered (attempt {}/{})", limiter_.recent_attempts(),
                      limiter_.max_attempts());
            return Outcome::recovered;
        }
        log::error("GL: context recovery failed; closing");
        std::forward<FatalFn>(fatal)();
        return Outcome::fatal;
    }

    [[nodiscard]] const ResetLimiter& limiter() const noexcept { return limiter_; }

private:
    ResetLimiter limiter_;
};

// Guards wl_egl_window_resize against a null handle or fatal context-loss shutdown when queued
// Wayland configure/scale events still arrive before the loop exits.
template <typename WindowType, typename ResizeFn>
inline bool resize_egl_window(bool context_lost_fatal, WindowType* egl_window, std::int32_t width,
                              std::int32_t height, ResizeFn&& resize) {
    if (context_lost_fatal || egl_window == nullptr) {
        return false;
    }
    std::forward<ResizeFn>(resize)(egl_window, width, height);
    return true;
}

// EGL operations for rendering a one-shot drag-icon surface (Window::make_drag_icon and tests).
struct DragIconOps {
    std::function<std::pair<bool, EGLint>()> make_icon_current;
    std::function<void()> render;
    std::function<std::pair<bool, EGLint>()> swap_icon;
    std::function<GLenum()> reset_status;
    std::function<std::pair<bool, EGLint>()> restore_main_current;
    std::function<void()> detach;
    std::function<void()> destroy_icon_surface;
    std::function<bool(GLenum)> on_context_lost;
    std::function<void()> mark_dirty;
};

// Runs the bind -> render -> swap -> reset-check -> restore-main sequence for a drag icon.
// Never triggers synchronous redraws on recovery (marks dirty instead to avoid re-entering draw
// from inside a pointer/drag handler).
[[nodiscard]] inline bool run_drag_icon_pass(const DragIconOps& ops) {
    const auto [icon_bound, bind_err] = ops.make_icon_current();
    if (!icon_bound) {
        ops.destroy_icon_surface();
        if (bind_err == EGL_CONTEXT_LOST) {
            if (ops.on_context_lost(kUnknownContextReset)) {
                ops.mark_dirty();
            }
            return false;
        }
        log::warn("drag image: eglMakeCurrent failed (0x{:04x})", bind_err);
        const auto [restored, restore_err] = ops.restore_main_current();
        if (!restored && restore_err == EGL_CONTEXT_LOST &&
            ops.on_context_lost(kUnknownContextReset)) {
            ops.mark_dirty();
        }
        return false;
    }
    ops.render();
    const auto [swapped, swap_err] = ops.swap_icon();
    if (!swapped) {
        if (swap_err == EGL_CONTEXT_LOST) {
            ops.detach();
            ops.destroy_icon_surface();
            if (ops.on_context_lost(kUnknownContextReset)) {
                ops.mark_dirty();
            }
            return false;
        }
        log::warn("drag image: eglSwapBuffers failed (0x{:04x})", swap_err);
    }
    if (const GLenum reset = ops.reset_status(); reset != GL_NO_ERROR) {
        ops.detach();
        ops.destroy_icon_surface();
        if (ops.on_context_lost(reset)) {
            ops.mark_dirty();
        }
        return false;
    }
    const auto [restored, restore_err] = ops.restore_main_current();
    if (!restored) {
        ops.detach();
        ops.destroy_icon_surface();
        if (restore_err == EGL_CONTEXT_LOST) {
            if (ops.on_context_lost(kUnknownContextReset)) {
                ops.mark_dirty();
            }
        } else {
            log::warn("drag image: restoring main eglMakeCurrent failed (0x{:04x})", restore_err);
        }
        return false;
    }
    return true;
}

}  // namespace nordend::ui
