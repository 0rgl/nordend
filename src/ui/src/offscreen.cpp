#include "nordend/ui/offscreen.hpp"

#include <EGL/eglext.h>
#include <stdexcept>
#include <utility>

#include "egl_robustness.hpp"
#include "nordend/ui/texture.hpp"

namespace nordend::ui {

Offscreen::Offscreen(std::int32_t width, std::int32_t height)
    : width_{width},
      height_{height},
      display_{eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, nullptr)} {
    if (display_ == EGL_NO_DISPLAY || eglInitialize(display_, &major_, &minor_) != EGL_TRUE) {
        throw std::runtime_error{"surfaceless EGL display unavailable"};
    }
    eglBindAPI(EGL_OPENGL_ES_API);
    const char* const extensions = eglQueryString(display_, EGL_EXTENSIONS);
    const ContextCreateResult created =
        create_gles3_context(display_, EGL_NO_CONFIG_KHR, major_, minor_, extensions);
    context_ = created.context;
    robust_ = created.robust;
    if (context_ == EGL_NO_CONTEXT ||
        eglMakeCurrent(display_, EGL_NO_SURFACE, EGL_NO_SURFACE, context_) != EGL_TRUE) {
        if (context_ != EGL_NO_CONTEXT) {
            eglDestroyContext(display_, context_);
        }
        eglTerminate(display_);
        throw std::runtime_error{"cannot create a surfaceless OpenGL ES 3.0 context"};
    }
    get_reset_status_ = resolve_reset_status(robust_);
    if (!init_framebuffer()) {
        eglMakeCurrent(display_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        eglDestroyContext(display_, context_);
        eglTerminate(display_);
        throw std::runtime_error{"framebuffer incomplete"};
    }
    previous_max_texture_size_ = Texture::max_size();
    max_texture_size_ = Texture::refresh_max_size();
}

Offscreen::~Offscreen() {
    Texture::set_max_size(previous_max_texture_size_);
    if (context_ != EGL_NO_CONTEXT) {
        if (fbo_ != 0) {
            glDeleteFramebuffers(1, &fbo_);
        }
        if (color_ != 0) {
            glDeleteRenderbuffers(1, &color_);
        }
        eglMakeCurrent(display_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        eglDestroyContext(display_, context_);
    }
    eglTerminate(display_);
}

bool Offscreen::init_framebuffer() {
    glGenRenderbuffers(1, &color_);
    glBindRenderbuffer(GL_RENDERBUFFER, color_);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, width_, height_);
    glGenFramebuffers(1, &fbo_);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo_);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, color_);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        glDeleteFramebuffers(1, &fbo_);
        glDeleteRenderbuffers(1, &color_);
        fbo_ = 0;
        color_ = 0;
        return false;
    }
    return true;
}

GLenum Offscreen::graphics_reset_status() const {
    if (reset_status_override_) {
        return reset_status_override_();
    }
    if (get_reset_status_ != nullptr) {
        return get_reset_status_();
    }
    return GL_NO_ERROR;
}

void Offscreen::set_reset_status_override(std::function<GLenum()> status) {
    reset_status_override_ = std::move(status);
}

bool Offscreen::recreate() {
    // Old handles belong to the lost context; never glDelete* them into the replacement.
    Texture::advance_context_generation();
    fbo_ = 0;
    color_ = 0;
    get_reset_status_ = nullptr;
    robust_ = false;
    eglMakeCurrent(display_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    if (context_ != EGL_NO_CONTEXT) {
        eglDestroyContext(display_, context_);
        context_ = EGL_NO_CONTEXT;
    }
    if (eglBindAPI(EGL_OPENGL_ES_API) != EGL_TRUE) {
        return false;
    }
    const char* const extensions = eglQueryString(display_, EGL_EXTENSIONS);
    const ContextCreateResult created =
        create_gles3_context(display_, EGL_NO_CONFIG_KHR, major_, minor_, extensions);
    context_ = created.context;
    robust_ = created.robust;
    if (context_ == EGL_NO_CONTEXT ||
        eglMakeCurrent(display_, EGL_NO_SURFACE, EGL_NO_SURFACE, context_) != EGL_TRUE) {
        if (context_ != EGL_NO_CONTEXT) {
            eglDestroyContext(display_, context_);
            context_ = EGL_NO_CONTEXT;
        }
        robust_ = false;
        return false;
    }
    get_reset_status_ = resolve_reset_status(robust_);
    if (!init_framebuffer()) {
        eglMakeCurrent(display_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        eglDestroyContext(display_, context_);
        context_ = EGL_NO_CONTEXT;
        robust_ = false;
        get_reset_status_ = nullptr;
        return false;
    }
    max_texture_size_ = Texture::refresh_max_size();
    return true;
}

}  // namespace nordend::ui
