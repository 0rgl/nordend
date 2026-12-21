#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

#include "nordend/ui/color.hpp"
#include "nordend/ui/geometry.hpp"
#include "nordend/ui/text.hpp"
#include "nordend/ui/texture.hpp"

namespace nordend::ui {

// Whole physical pixels from the buffer's top-left.
struct PixelRect {
    std::int32_t x{0};
    std::int32_t y{0};
    std::int32_t width{0};
    std::int32_t height{0};

    bool operator==(const PixelRect&) const = default;
};

// A colour for the bytes [start, end) of a line of text (syntax colours).
struct ColorRun {
    std::uint32_t start{0};
    std::uint32_t end{0};
    Color color{};
};

// One soft shadow under a window (Renderer::frame_window), in logical pixels.
struct WindowShadow {
    float blur{0.0F};      // Gaussian sigma
    float offset_y{0.0F};  // downwards
    Color color{};
};

struct BoxStyle {
    Color fill{};
    Corners radius{};
    float border_width{0.0F};  // drawn inside the box
    Color border{};
};

// One annular sector for Renderer::draw_sunburst_sectors (angles clockwise from 12 o'clock,
// radii and border_width in logical pixels). Adapted from noctalia-dev/luciole (MIT).
struct SunburstSectorDraw {
    float inner_radius{0.0F};
    float outer_radius{0.0F};
    float start_angle{0.0F};
    float sweep_angle{0.0F};
    Color fill{};
    Color border{};
    float border_width{0.0F};
};

// Batched 2D renderer for one GL context. Coordinates are logical pixels; the renderer maps
// them to physical pixels with the frame's scale and snaps box edges to the pixel grid so
// they stay sharp at fractional scales.
//
// Usage per frame: begin_frame, any number of draw/clip calls, end_frame. Draw order is
// paint order, also between boxes and text. Glyphs are rasterized on first use into atlases
// (coverage, and color once a color glyph comes) and reused across frames. An atlas starts at
// 1024x1024 and grows to 2048x2048 the first time it fills; whenever it fills, its glyphs start
// over. Requires the GL context to be
// current for every call, including construction and destruction. Throws std::runtime_error if the
// shaders fail to build.
class Renderer {
public:
    explicit Renderer(FontSystem& fonts);
    ~Renderer();

    Renderer(const Renderer&) = delete;
    Renderer& operator=(const Renderer&) = delete;
    Renderer(Renderer&&) = delete;
    Renderer& operator=(Renderer&&) = delete;

    // With margin > 0 (logical pixels), the window's content is the buffer less a margin on every
    // side: the whole buffer is cleared transparent, the content to clear, and every draw and
    // clip until end_frame takes the content's top-left as (0, 0). Without, the content is the
    // whole buffer. Background opacity affects the content clear and fill_background only.
    void begin_frame(std::int32_t buffer_width, std::int32_t buffer_height, float scale,
                     Color clear, float margin = 0.0F, float background_opacity = 1.0F);
    void end_frame();

    // After end_frame: where this frame differs from the one before, for the compositor. Every
    // draw is hashed into the tiles it reaches (kDamageTile pixels square) and the tiles compared
    // with the last frame's; the whole buffer for the first frame and when the size, the scale,
    // the clear or the window's frame changed. Empty when nothing changed.
    static constexpr std::int32_t kDamageTile = 64;

    [[nodiscard]] std::span<const PixelRect> damage() const noexcept { return damage_; }

    // The last frame never reached the screen (a failed swap): the next one damages everything.
    void forget_damage() noexcept { last_tiles_.clear(); }

    // Frames drawn for something else (a drag icon) leave the window's damage alone.
    void track_damage(bool track) noexcept { track_damage_ = track; }

    // With a margin: rounds the content's corners to radius, then puts outline (one pixel
    // around the content) and the shadows behind it, in the margin. Call after the content, with
    // no clip pushed. Nothing without a margin.
    void frame_window(float radius, std::span<const WindowShadow> shadows, Color outline);

    // The content's zoom until end_frame (1 at begin_frame): every draw after it is that much
    // larger, as if the output's scale were scale × zoom, so text stays sharp; frame_window keeps
    // the output's scale. The interface's size ([font] size).
    void set_zoom(float zoom) noexcept { scale_ = frame_scale_ * zoom; }

    // Logical pixels to physical: the frame's scale times the zoom.
    [[nodiscard]] float scale() const noexcept { return scale_; }

    [[nodiscard]] FontSystem& fonts() noexcept { return fonts_; }

    // GL_MAX_TEXTURE_SIZE queried once when the renderer was created on the current context.
    [[nodiscard]] std::uint32_t max_texture_size() const noexcept;

    // Forgets all GL handles (programs, buffers, VAOs, glyph atlases) without calling glDelete*,
    // used after a graphics reset before destroying the lost context. Subsequent draw calls are
    // safe no-ops until recreate() restores GL state.
    void abandon_gl() noexcept;

    // Rebuilds all GL programs, buffers, VAOs and glyph atlases on the newly current GL context
    // after a graphics reset, and forces the next frame to damage the whole surface.
    void recreate();

    // GPU bytes of the glyph atlases made by every Renderer in the process: one per window, and
    // each window is a process of its own (the memory report).
    [[nodiscard]] static std::size_t atlas_bytes() noexcept;

    void draw_box(const Rect& rect, const BoxStyle& style);

    void fill_rect(const Rect& rect, Color color) { draw_box(rect, {.fill = color}); }

    // Replaces the base background inside rect, respecting clips and background opacity.
    // Draw before foreground content: overlapping panels must not accumulate alpha.
    void fill_background(const Rect& rect, Color color);

    // Soft shadow of a rounded box; blur is the Gaussian sigma in logical pixels. Offset the
    // rect to move the shadow.
    void draw_shadow(const Rect& rect, const Corners& radius, float blur, Color color);

    // texture stretched over rect, cut to its rounded corners, at opacity (0-1).
    void draw_image(const Texture& texture, const Rect& rect, const Corners& radius = {},
                    float opacity = 1.0F);

    // Annular sectors centered at (center_x, center_y) in logical coordinates, antialiased by SDF
    // in one instanced draw call.
    void draw_sunburst_sectors(float center_x, float center_y,
                               std::span<const SunburstSectorDraw> sectors, float opacity = 1.0F);

    // One line of text; (x, y) is the top-left of the line box, size the font size, both in
    // logical pixels. With max_width > 0 the text is truncated with an ellipsis. Returns the
    // drawn width in logical pixels.
    float draw_text(std::string_view utf8, float x, float y, float size, Color color,
                    float max_width = 0.0F, Ellipsis ellipsis = Ellipsis::end,
                    Typeface typeface = Typeface::proportional);

    // Like draw_text, one shaping for the whole line, each glyph in the colour of the run holding
    // the byte it comes from (runs in order, apart), the others in color.
    float draw_text_runs(std::string_view utf8, float x, float y, float size, Color color,
                         std::span<const ColorRun> runs, float max_width = 0.0F,
                         Ellipsis ellipsis = Ellipsis::end,
                         Typeface typeface = Typeface::proportional);

    // Draws text shaped by FontSystem::layout at the current scale; (x, y) as in draw_text; with
    // runs, coloured as in draw_text_runs.
    void draw_layout(const TextLayout& layout, float x, float y, Color color,
                     std::span<const ColorRun> runs = {});

    // Restricts drawing to rect, intersected with the current clip, until pop_clip.
    void push_clip(const Rect& rect);
    void pop_clip();

private:
    struct Gl;
    struct BoxInstance;
    struct GlyphInstance;
    struct GlyphEntry;

    GlyphEntry rasterize(const ShapedGlyph& glyph, float pixel_size);
    void push_box(const BoxInstance& instance);
    void push_glyph(const GlyphInstance& instance);
    void flush();
    void apply_clip();
    // A draw over [x0, x1) x [y0, y1) (view pixels), cut to the clip, into the frame's tiles.
    void touch(float x0, float y0, float x1, float y1, std::uint64_t hash);

    std::unique_ptr<Gl> gl_;
    FontSystem& fonts_;
    std::vector<BoxInstance> boxes_;  // pending, at most one of the two lists is non-empty
    std::vector<GlyphInstance> glyphs_;
    void set_view(std::int32_t x, std::int32_t y, std::int32_t width, std::int32_t height);

    std::vector<Rect> clips_;  // logical; empty = the whole view
    std::int32_t buffer_width_{0};
    std::int32_t buffer_height_{0};
    // What draws reach, in physical pixels from the buffer's top-left: the content.
    std::int32_t view_x_{0};
    std::int32_t view_y_{0};
    std::int32_t view_width_{0};
    std::int32_t view_height_{0};
    float scale_{1.0F};        // frame_scale_ × the zoom
    float frame_scale_{1.0F};  // the output's, from begin_frame
    float background_opacity_{1.0F};

    // Damage: this frame's tiles, the last frame's, and what does not fit in tiles (size, scale,
    // clear, window frame); the glyph atlases' resets, since glyphs move in them.
    std::array<std::int32_t, 4> clip_px_{};  // view pixels: x0, y0, x1, y1, with a clip
    std::int32_t tile_columns_{0};
    std::int32_t tile_rows_{0};
    std::vector<std::uint64_t> tiles_;
    std::vector<std::uint64_t> last_tiles_;
    std::uint64_t frame_hash_{0};
    std::uint64_t last_frame_hash_{0};
    std::uint64_t atlas_resets_{0};
    std::vector<PixelRect> damage_;
    std::vector<std::size_t> damage_above_;  // end_frame's, kept between frames
    std::vector<std::size_t> damage_here_;
    bool track_damage_{true};
};

}  // namespace nordend::ui
