#include "nordend/ui/window.hpp"

#include <GLES3/gl3.h>
#include <algorithm>
#include <cmath>
#include <exception>
#include <format>
#include <span>
#include <stdexcept>
#include <utility>

#include "egl_robustness.hpp"
#include "nordend/core/log.hpp"
#include "nordend/ui/texture.hpp"

namespace nordend::ui {
namespace {

// fractional-scale-v1 sends scales as numerator over 120.
constexpr std::int32_t kScaleDenominator = 120;

// Physical size of a logical length, rounded half away from zero as the protocol asks.
std::int32_t to_physical(std::int32_t logical, std::int32_t scale_120) {
    return ((logical * scale_120) + (kScaleDenominator / 2)) / kScaleDenominator;
}

// The uint32_t values of a wl_array (configure's states, wm_capabilities).
std::span<const std::uint32_t> values_of(const wl_array* array) {
    if (array == nullptr || array->data == nullptr) {
        return {};
    }
    return {static_cast<const std::uint32_t*>(array->data), array->size / sizeof(std::uint32_t)};
}

std::uint32_t to_xdg_edge(Edge edge) {
    switch (edge) {
        case Edge::top:
            return XDG_TOPLEVEL_RESIZE_EDGE_TOP;
        case Edge::bottom:
            return XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM;
        case Edge::left:
            return XDG_TOPLEVEL_RESIZE_EDGE_LEFT;
        case Edge::right:
            return XDG_TOPLEVEL_RESIZE_EDGE_RIGHT;
        case Edge::top_left:
            return XDG_TOPLEVEL_RESIZE_EDGE_TOP_LEFT;
        case Edge::top_right:
            return XDG_TOPLEVEL_RESIZE_EDGE_TOP_RIGHT;
        case Edge::bottom_left:
            return XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM_LEFT;
        case Edge::bottom_right:
            return XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM_RIGHT;
    }
    return XDG_TOPLEVEL_RESIZE_EDGE_NONE;
}

const char* robustness_label(bool robust, bool has_reset_query) noexcept {
    if (!robust) {
        return "non-robust";
    }
    return has_reset_query ? "robust" : "robust, no reset query";
}

}  // namespace

struct Window::ResetState {
    GetGraphicsResetStatus get_reset_status{nullptr};
    ResetRecovery recovery;
};

void ConfiguredSize::apply(std::int32_t pending_width, std::int32_t pending_height,
                           const WindowState& state) noexcept {
    const bool constrained = state.maximized || state.fullscreen || state.tiled_left ||
                             state.tiled_right || state.tiled_top || state.tiled_bottom;
    if (pending_width > 0 && pending_height > 0) {
        width = pending_width;
        height = pending_height;
        if (!constrained) {
            normal_width = width;
            normal_height = height;
        }
    } else if (!constrained) {
        width = pending_width > 0 ? pending_width : normal_width;
        height = pending_height > 0 ? pending_height : normal_height;
        if (pending_width > 0) {
            normal_width = width;
        }
        if (pending_height > 0) {
            normal_height = height;
        }
    }
}

std::int32_t WindowFrame::margin(const WindowState& state, bool client_decorations,
                                 bool wanted) noexcept {
    const bool tiled =
        state.tiled_left || state.tiled_right || state.tiled_top || state.tiled_bottom;
    if (!wanted || !client_decorations || state.maximized || state.fullscreen || tiled) {
        return 0;
    }
    return kMargin;
}

static_assert(WindowOptions{}.corner_radius == WindowFrame::kRadius);

void WindowFrame::draw(Renderer& renderer, bool activated, float radius) {
    // Close to GTK's: a near shadow and a wide soft one, lighter for a window in the back.
    static constexpr Color kBlack = Color::rgb(0x000000);
    static constexpr std::array<WindowShadow, 2> kActive{{
        {.blur = 2.0F, .offset_y = 1.0F, .color = kBlack.with_alpha(0.22F)},
        {.blur = 8.0F, .offset_y = 3.0F, .color = kBlack.with_alpha(0.30F)},
    }};
    static constexpr std::array<WindowShadow, 2> kInactive{{
        {.blur = 1.5F, .offset_y = 1.0F, .color = kBlack.with_alpha(0.16F)},
        {.blur = 5.0F, .offset_y = 2.0F, .color = kBlack.with_alpha(0.18F)},
    }};
    renderer.frame_window(std::max(radius, 0.0F), activated ? kActive : kInactive,
                          kBlack.with_alpha(0.18F));
}

Window::Window(Display& display, EglContext& egl, FontSystem& fonts, const WindowOptions& options)
    : display_{display},
      egl_{egl},
      width_{options.width},
      height_{options.height},
      normal_width_{options.width},
      normal_height_{options.height},
      frame_wanted_{options.frame},
      corner_radius_{options.corner_radius},
      min_width_{options.min_width},
      min_height_{options.min_height},
      title_{options.title},
      background_{options.background},
      background_opacity_{options.background_opacity} {
    surface_.reset(wl_compositor_create_surface(display_.compositor()));

    static constexpr xdg_surface_listener kSurfaceListener{
        .configure = &Window::on_surface_configure,
    };
    xdg_surface_.reset(xdg_wm_base_get_xdg_surface(display_.wm_base(), surface_.get()));
    xdg_surface_add_listener(xdg_surface_.get(), &kSurfaceListener, this);

    static constexpr xdg_toplevel_listener kToplevelListener{
        .configure = &Window::on_toplevel_configure,
        .close = &Window::on_toplevel_close,
        .configure_bounds = &Window::on_toplevel_configure_bounds,
        .wm_capabilities = &Window::on_toplevel_wm_capabilities,
    };
    toplevel_.reset(xdg_surface_get_toplevel(xdg_surface_.get()));
    xdg_toplevel_add_listener(toplevel_.get(), &kToplevelListener, this);
    xdg_toplevel_set_title(toplevel_.get(), options.title.c_str());
    xdg_toplevel_set_app_id(toplevel_.get(), options.app_id.c_str());
    xdg_toplevel_set_min_size(toplevel_.get(), min_width_, min_height_);
    if (options.maximized) {
        xdg_toplevel_set_maximized(toplevel_.get());  // before the first commit: opens maximized
    }

    // Server-side asked for, or client-side when forced; the compositor's configure has the
    // last word, so the window never gets two title bars.
    auto* manager = display_.decoration_manager();
    client_decorations_ = manager == nullptr || options.force_client_decorations;
    if (manager == nullptr) {
        log::info("decorations: client-side, the compositor draws none");
    } else {
        static constexpr zxdg_toplevel_decoration_v1_listener kDecorationListener{
            .configure = &Window::on_decoration_configure,
        };
        decoration_.reset(
            zxdg_decoration_manager_v1_get_toplevel_decoration(manager, toplevel_.get()));
        zxdg_toplevel_decoration_v1_add_listener(decoration_.get(), &kDecorationListener, this);
        zxdg_toplevel_decoration_v1_set_mode(decoration_.get(),
                                             options.force_client_decorations
                                                 ? ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE
                                                 : ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
        if (options.force_client_decorations) {
            log::info("decorations: client-side asked for (Nordend's own header)");
        }
    }

    if (display_.viewporter() != nullptr && display_.fractional_scale_manager() != nullptr) {
        static constexpr wp_fractional_scale_v1_listener kScaleListener{
            .preferred_scale = &Window::on_preferred_scale,
        };
        viewport_.reset(wp_viewporter_get_viewport(display_.viewporter(), surface_.get()));
        fractional_scale_.reset(wp_fractional_scale_manager_v1_get_fractional_scale(
            display_.fractional_scale_manager(), surface_.get()));
        wp_fractional_scale_v1_add_listener(fractional_scale_.get(), &kScaleListener, this);
    }

    buffer_width_ = to_physical(width_, scale_120_);
    buffer_height_ = to_physical(height_, scale_120_);
    egl_window_.reset(wl_egl_window_create(surface_.get(), buffer_width_, buffer_height_));
    egl_surface_ =
        eglCreatePlatformWindowSurface(egl_.display(), egl_.config(), egl_window_.get(), nullptr);
    if (egl_surface_ == EGL_NO_SURFACE) {
        throw std::runtime_error{
            std::format("eglCreatePlatformWindowSurface failed (0x{:04x})", eglGetError())};
    }
    eglMakeCurrent(egl_.display(), egl_surface_, egl_surface_, egl_.context());
    // Never block in eglSwapBuffers: frame callbacks pace us, the event loop stays responsive.
    eglSwapInterval(egl_.display(), 0);
    // glGetString returns GLubyte*; the cast to char* is the documented way to print it.
    const auto* renderer = reinterpret_cast<const char*>(glGetString(GL_RENDERER));  // NOLINT
    const auto* version = reinterpret_cast<const char*>(glGetString(GL_VERSION));    // NOLINT
    reset_state_ = std::make_unique<ResetState>();
    reset_state_->get_reset_status = resolve_reset_status(egl_.robust());
    log::info("GL: {} | {} ({})", renderer != nullptr ? renderer : "unknown",
              version != nullptr ? version : "unknown",
              robustness_label(egl_.robust(), reset_state_->get_reset_status != nullptr));
    renderer_ = std::make_unique<Renderer>(fonts);

    // Initial commit without a buffer: the compositor answers with the first configure.
    wl_surface_commit(surface_.get());
}

Window::~Window() {
    drop_drag_icon();
    // GL objects must be deleted with their context current (skipped after fatal context loss,
    // where handles were already abandoned).
    if (renderer_ && !context_lost_fatal_ && egl_surface_ != EGL_NO_SURFACE &&
        egl_.context() != EGL_NO_CONTEXT) {
        eglMakeCurrent(egl_.display(), egl_surface_, egl_surface_, egl_.context());
    }
    renderer_.reset();
    eglMakeCurrent(egl_.display(), EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    if (egl_surface_ != EGL_NO_SURFACE) {
        eglDestroySurface(egl_.display(), egl_surface_);
    }
}

void Window::set_draw_handler(DrawHandler handler) {
    draw_handler_ = std::move(handler);
    request_redraw();
}

void Window::request_redraw() {
    if (context_lost_fatal_) {
        return;
    }
    dirty_ = true;
    if (configured_ && !frame_callback_) {
        draw();
    }
}

void Window::draw() {
    if (context_lost_fatal_) {
        return;
    }
    for (;;) {
        dirty_ = false;

        // Ask for the next frame callback before the swap commits this frame.
        static constexpr wl_callback_listener kFrameListener{.done = &Window::on_frame_done};
        frame_callback_.reset(wl_surface_frame(surface_.get()));
        wl_callback_add_listener(frame_callback_.get(), &kFrameListener, this);

        // The buffer is in physical pixels; the viewport maps it back onto the logical size.
        // Both are double-buffered state applied by the commit inside eglSwapBuffers.
        drawn_margin_ = margin_;
        if (viewport_) {
            wp_viewport_set_destination(viewport_.get(), width_ + (2 * margin_),
                                        height_ + (2 * margin_));
        }
        update_surface_regions();

        if (eglMakeCurrent(egl_.display(), egl_surface_, egl_surface_, egl_.context()) !=
            EGL_TRUE) {
            const EGLint err = eglGetError();
            frame_callback_.reset();
            if (err == EGL_CONTEXT_LOST && handle_context_lost(kUnknownContextReset)) {
                continue;
            }
            if (err != EGL_CONTEXT_LOST) {
                log::error("eglMakeCurrent failed (0x{:04x})", err);
            }
            return;
        }
        renderer_->begin_frame(buffer_width_, buffer_height_, static_cast<float>(scale()),
                               background_, static_cast<float>(margin_), background_opacity_);
        if (draw_handler_) {
            renderer_->set_zoom(zoom_);
            draw_handler_(*renderer_, Rect{0.0F, 0.0F, static_cast<float>(width_) / zoom_,
                                           static_cast<float>(height_) / zoom_});
        }
        if (margin_ > 0) {
            WindowFrame::draw(*renderer_, state_.activated, corner_radius_);
        }
        renderer_->end_frame();
        if (!swap()) {
            const EGLint err = eglGetError();
            if (err == EGL_CONTEXT_LOST) {
                frame_callback_.reset();
                if (handle_context_lost(kUnknownContextReset)) {
                    continue;
                }
                return;
            }
            log::error("eglSwapBuffers failed (0x{:04x})", err);
            renderer_->forget_damage();
        }
        if (reset_state_->get_reset_status != nullptr) {
            const GLenum reset = reset_state_->get_reset_status();
            if (reset != GL_NO_ERROR) {
                frame_callback_.reset();
                if (handle_context_lost(reset)) {
                    continue;
                }
                return;
            }
        }
        log::trace("frame {}x{} logical, {}x{} buffer", width_, height_, buffer_width_,
                   buffer_height_);
        return;
    }
}

bool Window::handle_context_lost(unsigned status) {
    const ResetRecovery::Outcome outcome = reset_state_->recovery.handle(
        static_cast<GLenum>(status), ResetRecovery::Clock::now(),
        [this] { return recreate_context(); }, [this] { on_fatal_context_lost(); });
    return outcome == ResetRecovery::Outcome::recovered;
}

bool Window::recreate_context() {
    // Invalidate all existing ui::Texture handles first so nothing glDelete*s them into the new
    // context, even if destroyed lazily later.
    Texture::advance_context_generation();
    drop_drag_icon();
    if (renderer_) {
        renderer_->abandon_gl();
    }
    reset_state_->get_reset_status = nullptr;
    eglMakeCurrent(egl_.display(), EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    if (egl_surface_ != EGL_NO_SURFACE) {
        eglDestroySurface(egl_.display(), egl_surface_);
        egl_surface_ = EGL_NO_SURFACE;
    }
    egl_window_.reset();
    if (!egl_.recreate()) {
        return false;
    }
    egl_window_.reset(wl_egl_window_create(surface_.get(), buffer_width_, buffer_height_));
    if (!egl_window_) {
        log::error("wl_egl_window_create failed during context recreate");
        return false;
    }
    egl_surface_ =
        eglCreatePlatformWindowSurface(egl_.display(), egl_.config(), egl_window_.get(), nullptr);
    if (egl_surface_ == EGL_NO_SURFACE) {
        log::error("eglCreatePlatformWindowSurface failed during context recreate (0x{:04x})",
                   eglGetError());
        return false;
    }
    if (eglMakeCurrent(egl_.display(), egl_surface_, egl_surface_, egl_.context()) != EGL_TRUE) {
        log::error("eglMakeCurrent failed during context recreate (0x{:04x})", eglGetError());
        return false;
    }
    eglSwapInterval(egl_.display(), 0);
    reset_state_->get_reset_status = resolve_reset_status(egl_.robust());
    log::info("GL: replacement context ready ({})",
              robustness_label(egl_.robust(), reset_state_->get_reset_status != nullptr));
    try {
        renderer_->recreate();
    } catch (const std::exception& error) {
        log::error("renderer recreate failed: {}", error.what());
        return false;
    }
    regions_for_ = {-1, -1, -1, -1, -1};
    if (context_lost_handler_) {
        context_lost_handler_();
    }
    return true;
}

void Window::on_fatal_context_lost() {
    context_lost_fatal_ = true;
    frame_callback_.reset();
    Texture::advance_context_generation();
    drop_drag_icon();
    if (renderer_) {
        renderer_->abandon_gl();
    }
    reset_state_->get_reset_status = nullptr;
    eglMakeCurrent(egl_.display(), EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    if (context_lost_fatal_handler_) {
        context_lost_fatal_handler_();
    }
}

bool Window::swap() {
    const EglContext::SwapWithDamage swap_with_damage = egl_.swap_with_damage();
    const std::span<const PixelRect> damage = renderer_->damage();
    if (swap_with_damage == nullptr ||
        (damage.size() == 1 &&
         damage.front() == PixelRect{.width = buffer_width_, .height = buffer_height_})) {
        return eglSwapBuffers(egl_.display(), egl_surface_) == EGL_TRUE;
    }
    // EGL counts rows from the bottom. No rect would mean the whole surface: a frame that changed
    // nothing still goes out (frame callbacks pace the next one), with one pixel.
    damage_rects_.clear();
    for (const PixelRect& rect : damage) {
        damage_rects_.insert(damage_rects_.end(), {rect.x, buffer_height_ - rect.y - rect.height,
                                                   rect.width, rect.height});
    }
    if (damage_rects_.empty()) {
        damage_rects_ = {0, 0, 1, 1};
    }
    return swap_with_damage(egl_.display(), egl_surface_, damage_rects_.data(),
                            static_cast<EGLint>(damage_rects_.size() / 4)) == EGL_TRUE;
}

wl_surface* Window::make_drag_icon(std::int32_t width, std::int32_t height,
                                   const DrawHandler& draw) {
    if (context_lost_fatal_) {
        return nullptr;
    }
    drop_drag_icon();
    width = static_cast<std::int32_t>(std::ceil(static_cast<float>(width) * zoom_));
    height = static_cast<std::int32_t>(std::ceil(static_cast<float>(height) * zoom_));
    DragIcon icon;
    icon.surface.reset(wl_compositor_create_surface(display_.compositor()));
    // Sharp at a fractional scale through a viewport; else at scale 1.
    const std::int32_t scale_120 =
        display_.viewporter() != nullptr ? scale_120_ : kScaleDenominator;
    const std::int32_t buffer_width = std::max(1, to_physical(width, scale_120));
    const std::int32_t buffer_height = std::max(1, to_physical(height, scale_120));
    if (display_.viewporter() != nullptr) {
        icon.viewport.reset(wp_viewporter_get_viewport(display_.viewporter(), icon.surface.get()));
        wp_viewport_set_destination(icon.viewport.get(), width, height);
    }
    icon.egl_window.reset(wl_egl_window_create(icon.surface.get(), buffer_width, buffer_height));
    icon.egl_surface = eglCreatePlatformWindowSurface(egl_.display(), egl_.config(),
                                                      icon.egl_window.get(), nullptr);
    if (icon.egl_surface == EGL_NO_SURFACE) {
        log::warn("drag image: eglCreatePlatformWindowSurface failed (0x{:04x})", eglGetError());
        return nullptr;
    }
    const DragIconOps ops{
        .make_icon_current = [&] -> std::pair<bool, EGLint> {
            const bool ok = eglMakeCurrent(egl_.display(), icon.egl_surface, icon.egl_surface,
                                           egl_.context()) == EGL_TRUE;
            return {ok, ok ? EGL_SUCCESS : eglGetError()};
        },
        .render =
            [&] {
                eglSwapInterval(egl_.display(), 0);
                renderer_->track_damage(false);
                renderer_->begin_frame(buffer_width, buffer_height,
                                       static_cast<float>(scale_120) / kScaleDenominator,
                                       background_);
                renderer_->set_zoom(zoom_);
                draw(*renderer_, Rect{0.0F, 0.0F, static_cast<float>(width) / zoom_,
                                      static_cast<float>(height) / zoom_});
                renderer_->end_frame();
                renderer_->track_damage(true);
            },
        .swap_icon = [&] -> std::pair<bool, EGLint> {
            const bool ok = eglSwapBuffers(egl_.display(), icon.egl_surface) == EGL_TRUE;
            return {ok, ok ? EGL_SUCCESS : eglGetError()};
        },
        .reset_status = [&] -> GLenum {
            return reset_state_->get_reset_status != nullptr ? reset_state_->get_reset_status()
                                                             : GL_NO_ERROR;
        },
        .restore_main_current = [&] -> std::pair<bool, EGLint> {
            const bool ok = eglMakeCurrent(egl_.display(), egl_surface_, egl_surface_,
                                           egl_.context()) == EGL_TRUE;
            return {ok, ok ? EGL_SUCCESS : eglGetError()};
        },
        .detach =
            [&] { eglMakeCurrent(egl_.display(), EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT); },
        .destroy_icon_surface =
            [&] {
                if (icon.egl_surface != EGL_NO_SURFACE) {
                    eglDestroySurface(egl_.display(), icon.egl_surface);
                    icon.egl_surface = EGL_NO_SURFACE;
                }
            },
        .on_context_lost = [&](GLenum status) { return handle_context_lost(status); },
        .mark_dirty = [&] { dirty_ = true; },
    };
    if (!run_drag_icon_pass(ops)) {
        return nullptr;
    }
    drag_icon_ = std::move(icon);
    return drag_icon_.surface.get();
}

void Window::drop_drag_icon() {
    if (drag_icon_.egl_surface != EGL_NO_SURFACE) {
        eglDestroySurface(egl_.display(), drag_icon_.egl_surface);
    }
    drag_icon_ = DragIcon{};
}

void Window::update_buffer_size() {
    margin_ = WindowFrame::margin(state_, client_decorations_, frame_wanted_);
    const std::int32_t width = to_physical(width_ + (2 * margin_), scale_120_);
    const std::int32_t height = to_physical(height_ + (2 * margin_), scale_120_);
    if (width != buffer_width_ || height != buffer_height_) {
        buffer_width_ = width;
        buffer_height_ = height;
        resize_egl_window(context_lost_fatal_, egl_window_.get(), buffer_width_, buffer_height_,
                          [](wl_egl_window* win, std::int32_t w, std::int32_t h) {
                              wl_egl_window_resize(win, w, h, 0, 0);
                          });
    }
}

void Window::update_surface_regions() {
    const bool is_opaque = background_opacity_ >= 1.0F;
    // The opaque region leaves out the rounded corners, whole logical pixels.
    const auto radius = static_cast<std::int32_t>(std::ceil(std::max(corner_radius_, 0.0F)));
    const std::array<std::int32_t, 5> wanted{width_, height_, margin_, radius, is_opaque ? 1 : 0};
    if (wanted == regions_for_) {
        return;
    }
    regions_for_ = wanted;
    const std::int32_t m = margin_;
    xdg_surface_set_window_geometry(xdg_surface_.get(), m, m, width_, height_);

    // The pointer reaches the window and the frame's resize band; the shadow beyond it lets
    // clicks through to what is below.
    if (m > 0) {
        const auto band = static_cast<std::int32_t>(WindowFrame::kResizeBand);
        wl_region* input = wl_compositor_create_region(display_.compositor());
        wl_region_add(input, m - band, m - band, width_ + (2 * band), height_ + (2 * band));
        wl_surface_set_input_region(surface_.get(), input);
        wl_region_destroy(input);
    } else {
        wl_surface_set_input_region(surface_.get(), nullptr);  // the whole surface
    }

    // Transparency can change on config reload without changing the window geometry.
    if (!is_opaque) {
        wl_surface_set_opaque_region(surface_.get(), nullptr);
        return;
    }

    // Opaque: the window but its rounded corners, so the compositor need not blend it.
    const std::int32_t r = m > 0 ? radius : 0;
    wl_region* opaque = wl_compositor_create_region(display_.compositor());
    wl_region_add(opaque, m, m + r, width_, std::max(0, height_ - (2 * r)));
    if (r > 0) {
        wl_region_add(opaque, m + r, m, std::max(0, width_ - (2 * r)), height_);
    }
    wl_surface_set_opaque_region(surface_.get(), opaque);
    wl_region_destroy(opaque);
}

void Window::on_surface_configure(void* data, xdg_surface* surface, std::uint32_t serial) {
    auto& self = *static_cast<Window*>(data);
    xdg_surface_ack_configure(surface, serial);
    const bool was_configured = self.configured_;
    const bool was_activated = self.state_.activated;
    self.configured_ = true;
    self.state_ = self.pending_state_;
    ConfiguredSize size{.width = self.width_,
                        .height = self.height_,
                        .normal_width = self.normal_width_,
                        .normal_height = self.normal_height_};
    size.apply(self.pending_width_, self.pending_height_, self.state_);
    self.width_ = size.width;
    self.height_ = size.height;
    self.normal_width_ = size.normal_width;
    self.normal_height_ = size.normal_height;
    self.update_buffer_size();  // the size, or the state that sets the frame, may have changed
    // Every configure needs a commit to apply its ack; with a frame in flight the commit
    // happens on the next frame callback, which keeps interactive resizing at display rate.
    self.request_redraw();
    if (was_configured && self.state_.activated != was_activated && self.activated_handler_) {
        self.activated_handler_(self.state_.activated);
    }
}

void Window::on_toplevel_configure(void* data, xdg_toplevel* /*toplevel*/, std::int32_t width,
                                   std::int32_t height, wl_array* states) {
    auto& self = *static_cast<Window*>(data);
    self.pending_width_ = width;
    self.pending_height_ = height;
    WindowState& state = self.pending_state_;
    state.maximized = state.fullscreen = state.activated = false;
    state.tiled_left = state.tiled_right = state.tiled_top = state.tiled_bottom = false;
    for (const std::uint32_t value : values_of(states)) {
        switch (value) {
            case XDG_TOPLEVEL_STATE_MAXIMIZED:
                state.maximized = true;
                break;
            case XDG_TOPLEVEL_STATE_FULLSCREEN:
                state.fullscreen = true;
                break;
            case XDG_TOPLEVEL_STATE_ACTIVATED:
                state.activated = true;
                break;
            case XDG_TOPLEVEL_STATE_TILED_LEFT:
                state.tiled_left = true;
                break;
            case XDG_TOPLEVEL_STATE_TILED_RIGHT:
                state.tiled_right = true;
                break;
            case XDG_TOPLEVEL_STATE_TILED_TOP:
                state.tiled_top = true;
                break;
            case XDG_TOPLEVEL_STATE_TILED_BOTTOM:
                state.tiled_bottom = true;
                break;
            default:
                break;
        }
    }
}

void Window::on_toplevel_close(void* data, xdg_toplevel* /*toplevel*/) {
    auto& self = *static_cast<Window*>(data);
    if (self.close_handler_) {
        self.close_handler_();
    }
}

void Window::on_toplevel_configure_bounds(void* /*data*/, xdg_toplevel* /*toplevel*/,
                                          std::int32_t width, std::int32_t height) {
    log::debug("configure bounds {}x{}", width, height);
}

void Window::on_toplevel_wm_capabilities(void* data, xdg_toplevel* /*toplevel*/,
                                         wl_array* capabilities) {
    // Sent before a configure; replaces the "everything" assumed without it.
    auto& self = *static_cast<Window*>(data);
    WindowState& state = self.pending_state_;
    state.can_minimize = state.can_maximize = state.has_window_menu = false;
    for (const std::uint32_t value : values_of(capabilities)) {
        state.can_minimize = state.can_minimize || value == XDG_TOPLEVEL_WM_CAPABILITIES_MINIMIZE;
        state.can_maximize = state.can_maximize || value == XDG_TOPLEVEL_WM_CAPABILITIES_MAXIMIZE;
        state.has_window_menu =
            state.has_window_menu || value == XDG_TOPLEVEL_WM_CAPABILITIES_WINDOW_MENU;
    }
}

void Window::move(wl_seat* seat, std::uint32_t serial) {
    if (seat != nullptr) {
        xdg_toplevel_move(toplevel_.get(), seat, serial);
    }
}

void Window::resize(wl_seat* seat, std::uint32_t serial, Edge edge) {
    if (seat != nullptr) {
        xdg_toplevel_resize(toplevel_.get(), seat, serial, to_xdg_edge(edge));
    }
}

void Window::minimize() { xdg_toplevel_set_minimized(toplevel_.get()); }

void Window::set_zoom(float zoom) {
    if (!(zoom > 0.0F) || zoom == zoom_) {
        return;
    }
    zoom_ = zoom;
    xdg_toplevel_set_min_size(
        toplevel_.get(),
        static_cast<std::int32_t>(std::ceil(static_cast<float>(min_width_) * zoom)),
        static_cast<std::int32_t>(std::ceil(static_cast<float>(min_height_) * zoom)));
    request_redraw();
}

bool Window::set_parent(const std::string& handle) {
    if (display_.importer() == nullptr || handle.empty()) {
        return false;
    }
    parent_.reset(zxdg_importer_v2_import_toplevel(display_.importer(), handle.c_str()));
    static const zxdg_imported_v2_listener kListener{
        .destroyed =
            [](void* /*data*/, zxdg_imported_v2* /*imported*/) {
                log::info("window: the window it was over went away");
            },
    };
    zxdg_imported_v2_add_listener(parent_.get(), &kListener, nullptr);
    zxdg_imported_v2_set_parent_of(parent_.get(), surface_.get());
    if (display_.wm_dialog() != nullptr) {
        dialog_.reset(xdg_wm_dialog_v1_get_xdg_dialog(display_.wm_dialog(), toplevel_.get()));
        xdg_dialog_v1_set_modal(dialog_.get());
    }
    return true;
}

void Window::toggle_maximized() {
    if (state_.maximized) {
        xdg_toplevel_unset_maximized(toplevel_.get());
    } else {
        xdg_toplevel_set_maximized(toplevel_.get());
    }
}

void Window::show_window_menu(wl_seat* seat, std::uint32_t serial, float x, float y) {
    if (seat != nullptr) {
        xdg_toplevel_show_window_menu(toplevel_.get(), seat, serial, static_cast<std::int32_t>(x),
                                      static_cast<std::int32_t>(y));
    }
}

void Window::close() {
    if (close_handler_) {
        close_handler_();
    }
}

void Window::on_decoration_configure(void* data, zxdg_toplevel_decoration_v1* /*decoration*/,
                                     std::uint32_t mode) {
    auto& self = *static_cast<Window*>(data);
    const bool client = mode != ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE;
    if (client != self.client_decorations_ || !self.decoration_answered_) {
        // The compositor's answer has the last word: one title bar, never two.
        log::info("decorations: {}", client ? "Nordend's own (client-side)"
                                            : "the compositor's title bar (server-side)");
    }
    self.decoration_answered_ = true;
    self.client_decorations_ = client;
    self.update_buffer_size();
    self.request_redraw();
}

void Window::on_preferred_scale(void* data, wp_fractional_scale_v1* /*scale*/,
                                std::uint32_t scale_120) {
    auto& self = *static_cast<Window*>(data);
    const auto scale = static_cast<std::int32_t>(scale_120);
    if (scale == self.scale_120_) {
        return;
    }
    log::debug("preferred scale {:.3f}", static_cast<double>(scale) / kScaleDenominator);
    self.scale_120_ = scale;
    self.update_buffer_size();
    self.request_redraw();
}

void Window::on_frame_done(void* data, wl_callback* /*callback*/, std::uint32_t /*time_ms*/) {
    auto& self = *static_cast<Window*>(data);
    self.frame_callback_.reset();
    if (self.context_lost_fatal_) {
        return;
    }
    if (self.frame_shown_handler_) {
        self.frame_shown_handler_();
    }
    if (self.dirty_) {
        self.draw();
    }
}

}  // namespace nordend::ui
