#include "nordend/ui/renderer.hpp"

#include <GLES3/gl3.h>
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <format>
#include <iterator>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <unordered_map>

#include "glyph_atlas.hpp"
#include "nordend/core/log.hpp"

namespace nordend::ui {
namespace {

// Boxes: one instanced quad per primitive. The fragment shader evaluates the signed distance to
// a rounded box (per-corner radii) in physical pixels: coverage gives 1-pixel antialiasing, an
// inner offset of the same distance gives the border, and a Gaussian falloff of the distance
// gives the shadow (an approximation of a blurred rounded box, exact on straight edges).
constexpr const char* kBoxVertexShader = R"glsl(#version 300 es
layout(location = 0) in vec2 a_corner;        // unit quad, 0..1
layout(location = 1) in vec4 a_rect;          // physical x, y, width, height
layout(location = 2) in vec4 a_radii;         // top-left, top-right, bottom-right, bottom-left
layout(location = 3) in vec4 a_fill;          // premultiplied
layout(location = 4) in vec4 a_border_color;  // premultiplied
layout(location = 5) in vec2 a_params;        // border width, shadow sigma (0 = box)

uniform vec2 u_viewport;

out vec2 v_pos;
flat out vec4 v_rect;
flat out vec4 v_radii;
flat out vec4 v_fill;
flat out vec4 v_border_color;
flat out vec2 v_params;

void main() {
    float pad = a_params.y > 0.0 ? 3.0 * a_params.y : 1.0;
    vec2 pos = a_rect.xy - pad + a_corner * (a_rect.zw + 2.0 * pad);
    v_pos = pos;
    v_rect = a_rect;
    v_radii = a_radii;
    v_fill = a_fill;
    v_border_color = a_border_color;
    v_params = a_params;
    vec2 ndc = pos / u_viewport * 2.0 - 1.0;
    gl_Position = vec4(ndc.x, -ndc.y, 0.0, 1.0);
}
)glsl";

constexpr const char* kBoxFragmentShader = R"glsl(#version 300 es
precision highp float;

in vec2 v_pos;
flat in vec4 v_rect;
flat in vec4 v_radii;
flat in vec4 v_fill;
flat in vec4 v_border_color;
flat in vec2 v_params;

// Enabled only while drawing the window frame: its shadow and outline belong outside
// the rounded content, even when that content is translucent.
uniform vec4 u_frame_content;
uniform float u_frame_radius;

out vec4 o_color;

float rounded_box_distance(vec2 p, vec2 half_size, vec4 radii) {
    float r = p.x < 0.0 ? (p.y < 0.0 ? radii.x : radii.w) : (p.y < 0.0 ? radii.y : radii.z);
    r = min(r, min(half_size.x, half_size.y));
    vec2 q = abs(p) - half_size + r;
    return min(max(q.x, q.y), 0.0) + length(max(q, 0.0)) - r;
}

// Abramowitz-Stegun style approximation of erf, max error ~5e-4.
float erf_approx(float x) {
    float s = sign(x);
    float a = abs(x);
    float t = 1.0 + (0.278393 + (0.230389 + 0.078108 * (a * a)) * a) * a;
    t *= t;
    return s - s / (t * t);
}

void main() {
    float outside = 1.0;
    if (u_frame_content.z > 0.0) {
        vec2 half_content = u_frame_content.zw * 0.5;
        float content_d = rounded_box_distance(v_pos - (u_frame_content.xy + half_content),
                                               half_content, vec4(u_frame_radius));
        outside = clamp(0.5 + content_d, 0.0, 1.0);
        if (outside == 0.0) {
            discard;
        }
    }
    vec2 half_size = v_rect.zw * 0.5;
    vec2 p = v_pos - (v_rect.xy + half_size);
    float d = rounded_box_distance(p, half_size, v_radii);

    float sigma = v_params.y;
    if (sigma > 0.0) {
        float alpha = 0.5 - 0.5 * erf_approx(d / (sigma * 1.41421356));
        o_color = v_fill * (alpha * outside);
        return;
    }

    float coverage = clamp(0.5 - d, 0.0, 1.0);
    float inner = clamp(0.5 - (d + v_params.x), 0.0, 1.0);
    o_color = (v_fill * inner + v_border_color * (coverage - inner)) * outside;
}
)glsl";

// Glyphs: one textured quad per glyph, mapped 1:1 onto physical pixels. Coverage glyphs come
// from the R8 atlas and take the text color; color glyphs (emoji) come from the RGBA atlas and
// only take its alpha.
constexpr const char* kGlyphVertexShader = R"glsl(#version 300 es
layout(location = 0) in vec2 a_corner;
layout(location = 1) in vec4 a_rect;   // physical x, y, width, height
layout(location = 2) in vec4 a_uv;     // u0, v0, u1, v1
layout(location = 3) in vec4 a_color;  // premultiplied
layout(location = 4) in float a_kind;  // 0 = coverage, 1 = color

uniform vec2 u_viewport;

out vec2 v_uv;
flat out vec4 v_color;
flat out float v_kind;

void main() {
    vec2 pos = a_rect.xy + a_corner * a_rect.zw;
    v_uv = mix(a_uv.xy, a_uv.zw, a_corner);
    v_color = a_color;
    v_kind = a_kind;
    vec2 ndc = pos / u_viewport * 2.0 - 1.0;
    gl_Position = vec4(ndc.x, -ndc.y, 0.0, 1.0);
}
)glsl";

constexpr const char* kGlyphFragmentShader = R"glsl(#version 300 es
precision highp float;

in vec2 v_uv;
flat in vec4 v_color;
flat in float v_kind;

uniform sampler2D u_coverage;
uniform sampler2D u_color;

out vec4 o_color;

void main() {
    if (v_kind < 0.5) {
        o_color = v_color * texture(u_coverage, v_uv).r;
    } else {
        o_color = texture(u_color, v_uv) * v_color.a;
    }
}
)glsl";

// Images: one textured quad, cut to a rounded box with the same distance function as the boxes.
constexpr const char* kSunburstVertexShader = R"glsl(#version 300 es
// Annular sector SDF instanced renderer. Adapted from noctalia-dev/luciole (MIT).
layout(location = 0) in vec2 a_corner;
layout(location = 1) in vec4 a_rect;           // physical x, y, width, height
layout(location = 2) in vec4 a_center_radii;   // physical cx, cy, innerR, outerR
layout(location = 3) in vec4 a_angles_border;  // startA, sweepA, borderWidthPx, aaPx
layout(location = 4) in vec4 a_fill;           // straight RGBA
layout(location = 5) in vec4 a_border;         // straight RGBA

uniform vec2 u_viewport;

out vec2 v_pos;
flat out vec4 v_center_radii;
flat out vec4 v_angles_border;
flat out vec4 v_fill;
flat out vec4 v_border;

void main() {
    vec2 pos = a_rect.xy + a_corner * a_rect.zw;
    v_pos = pos;
    v_center_radii = a_center_radii;
    v_angles_border = a_angles_border;
    v_fill = a_fill;
    v_border = a_border;
    vec2 ndc = pos / u_viewport * 2.0 - 1.0;
    gl_Position = vec4(ndc.x, -ndc.y, 0.0, 1.0);
}
)glsl";

constexpr const char* kSunburstFragmentShader = R"glsl(#version 300 es
precision highp float;

in vec2 v_pos;
flat in vec4 v_center_radii;
flat in vec4 v_angles_border;
flat in vec4 v_fill;
flat in vec4 v_border;

out vec4 o_color;

const float TWO_PI = 6.28318530718;

void main() {
    vec2 p = v_pos - v_center_radii.xy;
    float r = length(p);
    float inner_r = v_center_radii.z;
    float outer_r = v_center_radii.w;
    float radial_dist = max(r - outer_r, inner_r - r);

    float sector_dist = radial_dist;
    float start_a = v_angles_border.x;
    float sweep_a = v_angles_border.y;

    if (sweep_a < TWO_PI - 0.0005) {
        float mid_a = start_a + sweep_a * 0.5;
        float half_a = sweep_a * 0.5;
        float c = cos(mid_a);
        float s = sin(mid_a);
        vec2 q = vec2(p.x * c + p.y * s, -p.x * s + p.y * c);
        q.x = abs(q.x);
        vec2 n = vec2(cos(half_a), sin(half_a));
        sector_dist = max(radial_dist, dot(q, n));
    }

    float aa = v_angles_border.w;
    float outer_cov = 1.0 - smoothstep(-aa, aa, sector_dist);
    if (outer_cov <= 0.0) {
        discard;
    }

    float bw = max(v_angles_border.z, 0.0);
    float inner_cov = bw > 0.0 ? (1.0 - smoothstep(-aa, aa, sector_dist + bw)) : outer_cov;
    float border_cov = clamp(outer_cov - inner_cov, 0.0, 1.0);

    float fill_a = inner_cov * v_fill.a;
    float border_a = border_cov * v_border.a;
    float alpha = fill_a + border_a;
    if (alpha <= 0.0) {
        discard;
    }
    vec3 rgb = v_fill.rgb * fill_a + v_border.rgb * border_a;
    o_color = vec4(rgb, alpha);
}
)glsl";

constexpr const char* kImageVertexShader = R"glsl(#version 300 es
layout(location = 0) in vec2 a_corner;
layout(location = 1) in vec4 a_rect;   // physical x, y, width, height
layout(location = 2) in vec4 a_radii;  // top-left, top-right, bottom-right, bottom-left
layout(location = 3) in float a_opacity;

uniform vec2 u_viewport;

out vec2 v_pos;
out vec2 v_uv;
flat out vec4 v_rect;
flat out vec4 v_radii;
flat out float v_opacity;

void main() {
    vec2 pos = a_rect.xy + a_corner * a_rect.zw;
    v_pos = pos;
    v_uv = a_corner;
    v_rect = a_rect;
    v_radii = a_radii;
    v_opacity = a_opacity;
    vec2 ndc = pos / u_viewport * 2.0 - 1.0;
    gl_Position = vec4(ndc.x, -ndc.y, 0.0, 1.0);
}
)glsl";

constexpr const char* kImageFragmentShader = R"glsl(#version 300 es
precision highp float;

in vec2 v_pos;
in vec2 v_uv;
flat in vec4 v_rect;
flat in vec4 v_radii;
flat in float v_opacity;

uniform sampler2D u_image;  // premultiplied

out vec4 o_color;

float rounded_box_distance(vec2 p, vec2 half_size, vec4 radii) {
    float r = p.x < 0.0 ? (p.y < 0.0 ? radii.x : radii.w) : (p.y < 0.0 ? radii.y : radii.z);
    r = min(r, min(half_size.x, half_size.y));
    vec2 q = abs(p) - half_size + r;
    return min(max(q.x, q.y), 0.0) + length(max(q, 0.0)) - r;
}

void main() {
    vec2 half_size = v_rect.zw * 0.5;
    float d = rounded_box_distance(v_pos - (v_rect.xy + half_size), half_size, v_radii);
    float coverage = clamp(0.5 - d, 0.0, 1.0);
    o_color = texture(u_image, v_uv) * (coverage * v_opacity);
}
)glsl";

constexpr std::size_t kMaxInstancesPerDraw = 4096;

GLuint compile_shader(GLenum type, const char* source) {
    const GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &source, nullptr);
    glCompileShader(shader);
    GLint ok = GL_FALSE;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (ok != GL_TRUE) {
        std::array<char, 1024> info{};
        glGetShaderInfoLog(shader, static_cast<GLsizei>(info.size()), nullptr, info.data());
        glDeleteShader(shader);
        throw std::runtime_error{std::format("shader compile failed: {}", info.data())};
    }
    return shader;
}

GLuint link_program(const char* vertex_source, const char* fragment_source) {
    const GLuint vertex = compile_shader(GL_VERTEX_SHADER, vertex_source);
    GLuint fragment = 0;
    try {
        fragment = compile_shader(GL_FRAGMENT_SHADER, fragment_source);
    } catch (...) {
        glDeleteShader(vertex);
        throw;
    }
    const GLuint program = glCreateProgram();
    glAttachShader(program, vertex);
    glAttachShader(program, fragment);
    glLinkProgram(program);
    glDeleteShader(vertex);  // flagged; freed with the program
    glDeleteShader(fragment);
    GLint ok = GL_FALSE;
    glGetProgramiv(program, GL_LINK_STATUS, &ok);
    if (ok != GL_TRUE) {
        std::array<char, 1024> info{};
        glGetProgramInfoLog(program, static_cast<GLsizei>(info.size()), nullptr, info.data());
        glDeleteProgram(program);
        throw std::runtime_error{std::format("shader link failed: {}", info.data())};
    }
    return program;
}

// Logical -> physical, rounded to the nearest pixel edge.
float snap(float logical, float scale) { return std::round(logical * scale); }

// Damage hashing: one 64-bit value per tile, every draw mixed in in paint order.
constexpr std::uint64_t mix(std::uint64_t hash, std::uint64_t value) {
    hash = (hash ^ value) * 0x9E3779B97F4A7C15U;
    return hash ^ (hash >> 32U);
}

template <class T>
std::uint64_t hash_of(const T& value, std::uint64_t seed) {
    static_assert(std::is_trivially_copyable_v<T> && sizeof(T) % sizeof(std::uint32_t) == 0);
    const auto words =
        std::bit_cast<std::array<std::uint32_t, sizeof(T) / sizeof(std::uint32_t)>>(value);
    for (const std::uint32_t word : words) {
        seed = mix(seed, word);
    }
    return seed;
}

std::uint64_t hash_of(float value) { return std::bit_cast<std::uint32_t>(value); }

// More rectangles than this become their bounding box.
constexpr std::size_t kMaxDamageRects = 64;

struct Attribute {
    GLuint location;
    GLint components;
    std::size_t offset;
};

// A program drawing instanced unit quads, with the per-instance attributes it reads.
class Pipeline {
public:
    Pipeline(const char* vertex_source, const char* fragment_source,
             std::span<const Attribute> attributes, std::size_t stride)
        : program_{link_program(vertex_source, fragment_source)},
          viewport_uniform_{glGetUniformLocation(program_, "u_viewport")} {
        glGenVertexArrays(1, &vao_);
        glBindVertexArray(vao_);

        static constexpr std::array<float, 8> kQuad{0, 0, 1, 0, 0, 1, 1, 1};
        glGenBuffers(1, &quad_vbo_);
        glBindBuffer(GL_ARRAY_BUFFER, quad_vbo_);
        glBufferData(GL_ARRAY_BUFFER, sizeof(kQuad), kQuad.data(), GL_STATIC_DRAW);
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, nullptr);

        glGenBuffers(1, &instance_vbo_);
        glBindBuffer(GL_ARRAY_BUFFER, instance_vbo_);
        for (const Attribute& attribute : attributes) {
            glEnableVertexAttribArray(attribute.location);
            // GL takes buffer offsets as pointers.
            glVertexAttribPointer(attribute.location, attribute.components, GL_FLOAT, GL_FALSE,
                                  static_cast<GLsizei>(stride),
                                  reinterpret_cast<const void*>(attribute.offset));  // NOLINT
            glVertexAttribDivisor(attribute.location, 1);
        }
        glBindVertexArray(0);
    }

    ~Pipeline() {
        if (instance_vbo_ != 0) {
            glDeleteBuffers(1, &instance_vbo_);
        }
        if (quad_vbo_ != 0) {
            glDeleteBuffers(1, &quad_vbo_);
        }
        if (vao_ != 0) {
            glDeleteVertexArrays(1, &vao_);
        }
        if (program_ != 0) {
            glDeleteProgram(program_);
        }
    }

    // Forgets handles from a lost context so ~Pipeline never deletes them in a replacement one.
    void abandon() noexcept {
        program_ = 0;
        vao_ = 0;
        quad_vbo_ = 0;
        instance_vbo_ = 0;
    }

    Pipeline(const Pipeline&) = delete;
    Pipeline& operator=(const Pipeline&) = delete;
    Pipeline(Pipeline&&) = delete;
    Pipeline& operator=(Pipeline&&) = delete;

    [[nodiscard]] GLuint program() const noexcept { return program_; }

    void draw(const void* instances, std::size_t count, std::size_t stride,
              std::int32_t viewport_width, std::int32_t viewport_height) const {
        glUseProgram(program_);
        glUniform2f(viewport_uniform_, static_cast<float>(viewport_width),
                    static_cast<float>(viewport_height));
        glBindVertexArray(vao_);
        glBindBuffer(GL_ARRAY_BUFFER, instance_vbo_);
        // Orphan the previous storage so the driver never waits for the last draw to finish.
        const auto bytes = static_cast<GLsizeiptr>(count * stride);
        glBufferData(GL_ARRAY_BUFFER, bytes, nullptr, GL_STREAM_DRAW);
        glBufferSubData(GL_ARRAY_BUFFER, 0, bytes, instances);
        glDrawArraysInstanced(GL_TRIANGLE_STRIP, 0, 4, static_cast<GLsizei>(count));
        glBindVertexArray(0);
    }

private:
    GLuint program_;
    GLint viewport_uniform_;
    GLuint vao_{0};
    GLuint quad_vbo_{0};
    GLuint instance_vbo_{0};
};

struct GlyphKey {
    std::uint32_t font;
    std::uint32_t glyph;
    std::uint32_t size_64;  // pixel size in 1/64 px

    bool operator==(const GlyphKey&) const = default;
};

struct GlyphKeyHash {
    std::size_t operator()(const GlyphKey& key) const noexcept {
        const auto a = (static_cast<std::uint64_t>(key.font) << 32U) | key.glyph;
        return std::hash<std::uint64_t>{}((a * 0x9E3779B97F4A7C15ULL) ^ key.size_64);
    }
};

}  // namespace

// Where a rasterized glyph lives in its atlas; width 0 for blank glyphs.
struct Renderer::GlyphEntry {
    std::array<float, 4> uv{};
    std::int32_t width{0};
    std::int32_t height{0};
    std::int32_t left{0};
    std::int32_t top{0};
    bool color{false};
};

// Mirrors the per-instance attributes of the box shader.
struct Renderer::BoxInstance {
    std::array<float, 4> rect;
    std::array<float, 4> radii;
    std::array<float, 4> fill;
    std::array<float, 4> border_color;
    std::array<float, 2> params;
};

// Mirrors the per-instance attributes of the image shader.
struct ImageInstance {
    std::array<float, 4> rect;
    std::array<float, 4> radii;
    float opacity;
};

// Mirrors the per-instance attributes of the sunburst shader.
struct SunburstInstance {
    std::array<float, 4> rect;
    std::array<float, 4> center_radii;
    std::array<float, 4> angles_border;
    std::array<float, 4> fill;
    std::array<float, 4> border;
};

// Mirrors the per-instance attributes of the glyph shader.
struct Renderer::GlyphInstance {
    std::array<float, 4> rect;
    std::array<float, 4> uv;
    std::array<float, 4> color;
    float kind;
};

struct Renderer::Gl {
    static constexpr std::array<Attribute, 5> kBoxAttributes{{
        {1, 4, offsetof(BoxInstance, rect)},
        {2, 4, offsetof(BoxInstance, radii)},
        {3, 4, offsetof(BoxInstance, fill)},
        {4, 4, offsetof(BoxInstance, border_color)},
        {5, 2, offsetof(BoxInstance, params)},
    }};
    static constexpr std::array<Attribute, 4> kGlyphAttributes{{
        {1, 4, offsetof(GlyphInstance, rect)},
        {2, 4, offsetof(GlyphInstance, uv)},
        {3, 4, offsetof(GlyphInstance, color)},
        {4, 1, offsetof(GlyphInstance, kind)},
    }};

    static constexpr std::array<Attribute, 3> kImageAttributes{{
        {1, 4, offsetof(ImageInstance, rect)},
        {2, 4, offsetof(ImageInstance, radii)},
        {3, 1, offsetof(ImageInstance, opacity)},
    }};
    static constexpr std::array<Attribute, 5> kSunburstAttributes{{
        {1, 4, offsetof(SunburstInstance, rect)},
        {2, 4, offsetof(SunburstInstance, center_radii)},
        {3, 4, offsetof(SunburstInstance, angles_border)},
        {4, 4, offsetof(SunburstInstance, fill)},
        {5, 4, offsetof(SunburstInstance, border)},
    }};

    Pipeline boxes{kBoxVertexShader, kBoxFragmentShader, kBoxAttributes, sizeof(BoxInstance)};
    Pipeline images{kImageVertexShader, kImageFragmentShader, kImageAttributes,
                    sizeof(ImageInstance)};
    Pipeline sunburst{kSunburstVertexShader, kSunburstFragmentShader, kSunburstAttributes,
                      sizeof(SunburstInstance)};
    Pipeline glyphs{kGlyphVertexShader, kGlyphFragmentShader, kGlyphAttributes,
                    sizeof(GlyphInstance)};
    GLint frame_content_uniform{glGetUniformLocation(boxes.program(), "u_frame_content")};
    GLint frame_radius_uniform{glGetUniformLocation(boxes.program(), "u_frame_radius")};
    std::uint32_t max_texture_size{Texture::refresh_max_size()};
    GlyphAtlas coverage_atlas{GL_R8, GL_RED, 1, max_texture_size};
    std::unique_ptr<GlyphAtlas> color_atlas;  // made for the first color glyph (an emoji)
    std::unordered_map<GlyphKey, GlyphEntry, GlyphKeyHash> entries;

    Gl() {
        glUseProgram(glyphs.program());
        glUniform1i(glGetUniformLocation(glyphs.program(), "u_coverage"), 0);
        glUniform1i(glGetUniformLocation(glyphs.program(), "u_color"), 1);
        glUseProgram(images.program());
        glUniform1i(glGetUniformLocation(images.program(), "u_image"), 0);
    }

    void abandon() noexcept {
        boxes.abandon();
        images.abandon();
        sunburst.abandon();
        glyphs.abandon();
        coverage_atlas.abandon();
        if (color_atlas) {
            color_atlas->abandon();
        }
        entries.clear();
    }
};

Renderer::Renderer(FontSystem& fonts) : gl_{std::make_unique<Gl>()}, fonts_{fonts} {
    boxes_.reserve(kMaxInstancesPerDraw);
    glyphs_.reserve(kMaxInstancesPerDraw);
}

Renderer::~Renderer() = default;

std::uint32_t Renderer::max_texture_size() const noexcept {
    return gl_ ? gl_->max_texture_size : 0U;
}

void Renderer::abandon_gl() noexcept {
    if (gl_) {
        gl_->abandon();
        gl_.reset();
    }
    boxes_.clear();
    glyphs_.clear();
    clips_.clear();
    last_tiles_.clear();
}

void Renderer::recreate() {
    abandon_gl();
    gl_ = std::make_unique<Gl>();
    atlas_resets_ = 0;
    last_frame_hash_ = 0;
}

void Renderer::begin_frame(std::int32_t buffer_width, std::int32_t buffer_height, float scale,
                           Color clear, float margin, float background_opacity) {
    if (!gl_) {
        return;
    }
    buffer_width_ = buffer_width;
    buffer_height_ = buffer_height;
    scale_ = scale;
    frame_scale_ = scale;
    background_opacity_ = std::clamp(background_opacity, 0.0F, 1.0F);
    boxes_.clear();
    glyphs_.clear();
    clips_.clear();

    const auto inset = std::clamp(static_cast<std::int32_t>(snap(std::max(margin, 0.0F), scale)), 0,
                                  std::min(buffer_width, buffer_height) / 2);
    glDisable(GL_SCISSOR_TEST);
    if (inset > 0) {
        glViewport(0, 0, buffer_width_, buffer_height_);
        glClearColor(0.0F, 0.0F, 0.0F, 0.0F);
        glClear(GL_COLOR_BUFFER_BIT);
    }
    set_view(inset, inset, buffer_width_ - (2 * inset), buffer_height_ - (2 * inset));
    if (inset > 0) {
        glEnable(GL_SCISSOR_TEST);
        glScissor(view_x_, buffer_height_ - view_y_ - view_height_, view_width_, view_height_);
    }
    clear.a *= background_opacity_;
    clear = clear.premultiplied();
    glClearColor(clear.r, clear.g, clear.b, clear.a);
    glClear(GL_COLOR_BUFFER_BIT);
    glDisable(GL_SCISSOR_TEST);
    glEnable(GL_BLEND);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);  // premultiplied alpha

    if (!track_damage_) {
        return;
    }
    tile_columns_ = (buffer_width_ + kDamageTile - 1) / kDamageTile;
    tile_rows_ = (buffer_height_ + kDamageTile - 1) / kDamageTile;
    tiles_.assign(static_cast<std::size_t>(tile_columns_) * static_cast<std::size_t>(tile_rows_),
                  0);
    frame_hash_ = 0;
    for (const std::uint64_t value :
         {static_cast<std::uint64_t>(buffer_width_), static_cast<std::uint64_t>(buffer_height_),
          static_cast<std::uint64_t>(inset), hash_of(scale), hash_of(background_opacity_),
          hash_of(clear.r), hash_of(clear.g), hash_of(clear.b), hash_of(clear.a)}) {
        frame_hash_ = mix(frame_hash_, value);
    }
}

void Renderer::set_view(std::int32_t x, std::int32_t y, std::int32_t width, std::int32_t height) {
    view_x_ = x;
    view_y_ = y;
    view_width_ = std::max(0, width);
    view_height_ = std::max(0, height);
    // GL's viewport origin is the bottom-left corner.
    glViewport(view_x_, buffer_height_ - view_y_ - view_height_, view_width_, view_height_);
}

void Renderer::frame_window(float radius, std::span<const WindowShadow> shadows, Color outline) {
    if (!gl_ || (view_x_ == 0 && view_y_ == 0)) {
        return;  // no margin: the compositor's frame, or none
    }
    if (!clips_.empty()) {
        log::warn("renderer: frame_window with {} clip(s) pushed", clips_.size());
        return;
    }
    flush();
    frame_hash_ = mix(frame_hash_, hash_of(radius));
    frame_hash_ = hash_of(outline, frame_hash_);
    for (const WindowShadow& shadow : shadows) {
        frame_hash_ = hash_of(shadow, frame_hash_);
    }
    const auto x = static_cast<float>(view_x_);
    const auto y = static_cast<float>(view_y_);
    const auto width = static_cast<float>(view_width_);
    const auto height = static_cast<float>(view_height_);
    const std::int32_t content_x = view_x_;
    const std::int32_t content_y = view_y_;
    const std::int32_t content_width = view_width_;
    const std::int32_t content_height = view_height_;
    set_view(0, 0, buffer_width_, buffer_height_);  // the margin too, in buffer pixels
    const float r = std::min(radius * frame_scale_, std::min(width, height) / 2.0F);

    // The corners: what lies outside the rounded window goes (dst × the box's coverage), one
    // corner square at a time so that the rest of the content is not touched.
    if (r > 0.0F) {
        glBlendFunc(GL_ZERO, GL_SRC_ALPHA);
        glEnable(GL_SCISSOR_TEST);
        const auto side = static_cast<std::int32_t>(std::ceil(r));
        const std::array<std::array<std::int32_t, 2>, 4> corners{{
            {content_x, content_y},
            {content_x + content_width - side, content_y},
            {content_x, content_y + content_height - side},
            {content_x + content_width - side, content_y + content_height - side},
        }};
        for (const auto& [cx, cy] : corners) {
            glScissor(cx, buffer_height_ - cy - side, side, side);
            push_box({.rect = {x, y, width, height},
                      .radii = {r, r, r, r},
                      .fill = {1.0F, 1.0F, 1.0F, 1.0F},
                      .border_color = {0.0F, 0.0F, 0.0F, 0.0F},
                      .params = {0.0F, 0.0F}});
            flush();
        }
        glDisable(GL_SCISSOR_TEST);
    }

    // Behind what is there (dst over src): the outline, then the shadows, nearest first. Only
    // in four bands, the margin and the corners' depth. Mask out the rounded content explicitly:
    // destination alpha alone cannot hide the frame behind a translucent background.
    glUseProgram(gl_->boxes.program());
    glUniform4f(gl_->frame_content_uniform, x, y, width, height);
    glUniform1f(gl_->frame_radius_uniform, r);
    glBlendFunc(GL_ONE_MINUS_DST_ALPHA, GL_ONE);
    glEnable(GL_SCISSOR_TEST);
    const Color line = outline.premultiplied();
    const auto depth = static_cast<std::int32_t>(std::ceil(r)) + 1;
    const std::int32_t top = content_y + depth;
    const std::int32_t bottom = content_y + content_height - depth;
    const std::int32_t left = content_x + depth;
    const std::int32_t right = content_x + content_width - depth;
    const std::array<std::array<std::int32_t, 4>, 4> bands{{
        {0, 0, buffer_width_, top},  // x, y, width, height
        {0, bottom, buffer_width_, buffer_height_ - bottom},
        {0, top, left, std::max(0, bottom - top)},
        {right, top, buffer_width_ - right, std::max(0, bottom - top)},
    }};
    for (const auto& [bx, by, bw, bh] : bands) {
        if (bw <= 0 || bh <= 0) {
            continue;
        }
        glScissor(bx, buffer_height_ - by - bh, bw, bh);
        push_box({.rect = {x - 1.0F, y - 1.0F, width + 2.0F, height + 2.0F},
                  .radii = {r + 1.0F, r + 1.0F, r + 1.0F, r + 1.0F},
                  .fill = {line.r, line.g, line.b, line.a},
                  .border_color = {0.0F, 0.0F, 0.0F, 0.0F},
                  .params = {0.0F, 0.0F}});
        for (const WindowShadow& shadow : shadows) {
            if (shadow.blur <= 0.0F) {
                continue;
            }
            const Color shade = shadow.color.premultiplied();
            push_box({.rect = {x, y + std::round(shadow.offset_y * frame_scale_), width, height},
                      .radii = {r, r, r, r},
                      .fill = {shade.r, shade.g, shade.b, shade.a},
                      .border_color = {0.0F, 0.0F, 0.0F, 0.0F},
                      .params = {0.0F, shadow.blur * frame_scale_}});
        }
        flush();
    }
    glUniform4f(gl_->frame_content_uniform, 0.0F, 0.0F, 0.0F, 0.0F);
    glDisable(GL_SCISSOR_TEST);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    set_view(content_x, content_y, content_width, content_height);
}

void Renderer::fill_background(const Rect& rect, Color color) {
    if (!gl_) {
        return;
    }
    color.a *= background_opacity_;
    color = color.premultiplied();
    // A scissored clear replaces the panel, avoiding accumulated alpha from the frame clear.
    // push_clip flushes previous draws; pop_clip restores the caller's clipping rectangle.
    // Unlike geometry, glClear ignores the viewport. Keep even an oversized panel out of
    // the transparent frame margin.
    const Rect content{0.0F, 0.0F, static_cast<float>(view_width_) / scale_,
                       static_cast<float>(view_height_) / scale_};
    push_clip(rect.intersect(content));
    glClearColor(color.r, color.g, color.b, color.a);
    glClear(GL_COLOR_BUFFER_BIT);
    touch(0.0F, 0.0F, static_cast<float>(view_width_), static_cast<float>(view_height_),
          hash_of(color, 4));
    pop_clip();
}

void Renderer::end_frame() {
    if (!gl_) {
        return;
    }
    flush();
    if (!clips_.empty()) {
        log::warn("renderer: {} clip(s) still pushed at end of frame", clips_.size());
    }
    if (!track_damage_) {
        return;
    }
    damage_.clear();
    const PixelRect whole{.x = 0, .y = 0, .width = buffer_width_, .height = buffer_height_};
    if (frame_hash_ != last_frame_hash_ || tiles_.size() != last_tiles_.size()) {
        damage_.push_back(whole);
    } else {
        // Changed tiles in runs along each row; a run under one of the same span grows it.
        std::vector<std::size_t>& above = damage_above_;  // rects ending on the row above
        std::vector<std::size_t>& here = damage_here_;
        above.clear();
        for (std::int32_t row = 0; row < tile_rows_; ++row) {
            here.clear();
            const auto changed = [&](std::int32_t column) {
                const std::size_t at =
                    (static_cast<std::size_t>(row) * static_cast<std::size_t>(tile_columns_)) +
                    static_cast<std::size_t>(column);
                return tiles_[at] != last_tiles_[at];
            };
            for (std::int32_t column = 0; column < tile_columns_;) {
                if (!changed(column)) {
                    ++column;
                    continue;
                }
                const std::int32_t start = column;
                while (column < tile_columns_ && changed(column)) {
                    ++column;
                }
                const PixelRect run{.x = start * kDamageTile,
                                    .y = row * kDamageTile,
                                    .width = (column - start) * kDamageTile,
                                    .height = kDamageTile};
                const auto grown = std::ranges::find_if(above, [&](std::size_t index) {
                    return damage_[index].x == run.x && damage_[index].width == run.width;
                });
                if (grown != above.end()) {
                    damage_[*grown].height += kDamageTile;
                    here.push_back(*grown);
                } else {
                    here.push_back(damage_.size());
                    damage_.push_back(run);
                }
            }
            std::swap(above, here);
        }
        for (PixelRect& rect : damage_) {
            rect.width = std::min(rect.width, buffer_width_ - rect.x);
            rect.height = std::min(rect.height, buffer_height_ - rect.y);
        }
        if (damage_.size() > kMaxDamageRects) {
            std::int32_t x0 = buffer_width_;
            std::int32_t y0 = buffer_height_;
            std::int32_t x1 = 0;
            std::int32_t y1 = 0;
            for (const PixelRect& rect : damage_) {
                x0 = std::min(x0, rect.x);
                y0 = std::min(y0, rect.y);
                x1 = std::max(x1, rect.x + rect.width);
                y1 = std::max(y1, rect.y + rect.height);
            }
            damage_.assign(1, {.x = x0, .y = y0, .width = x1 - x0, .height = y1 - y0});
        }
    }
    std::swap(tiles_, last_tiles_);
    last_frame_hash_ = frame_hash_;
}

void Renderer::touch(float x0, float y0, float x1, float y1, std::uint64_t hash) {
    if (!track_damage_ || !(x1 > x0) || !(y1 > y0)) {
        return;  // also NaN
    }
    // Within the buffer before the casts: a far-away or infinite draw stays defined.
    const auto limit = [](float value, std::int32_t size) {
        return std::clamp(value, -1.0F, static_cast<float>(size) + 1.0F);
    };
    auto left = static_cast<std::int32_t>(std::floor(limit(x0, buffer_width_)));
    auto top = static_cast<std::int32_t>(std::floor(limit(y0, buffer_height_)));
    auto right = static_cast<std::int32_t>(std::ceil(limit(x1, buffer_width_)));
    auto bottom = static_cast<std::int32_t>(std::ceil(limit(y1, buffer_height_)));
    if (!clips_.empty()) {
        left = std::max(left, clip_px_[0]);
        top = std::max(top, clip_px_[1]);
        right = std::min(right, clip_px_[2]);
        bottom = std::min(bottom, clip_px_[3]);
        hash = hash_of(clip_px_, hash);
    }
    left = std::max(left + view_x_, 0);
    top = std::max(top + view_y_, 0);
    right = std::min(right + view_x_, buffer_width_);
    bottom = std::min(bottom + view_y_, buffer_height_);
    if (right <= left || bottom <= top) {
        return;
    }
    for (std::int32_t row = top / kDamageTile; row <= (bottom - 1) / kDamageTile; ++row) {
        std::uint64_t* tile = tiles_.data() + (static_cast<std::ptrdiff_t>(row) * tile_columns_);
        for (std::int32_t column = left / kDamageTile; column <= (right - 1) / kDamageTile;
             ++column) {
            tile[column] = mix(tile[column], hash);
        }
    }
}

void Renderer::draw_box(const Rect& rect, const BoxStyle& style) {
    if (!gl_ || rect.empty()) {
        return;
    }
    const float x0 = snap(rect.x, scale_);
    const float y0 = snap(rect.y, scale_);
    const float x1 = snap(rect.right(), scale_);
    const float y1 = snap(rect.bottom(), scale_);
    if (x1 <= x0 || y1 <= y0) {
        return;
    }
    // Borders are whole physical pixels, at least one, so a 1 px border is a crisp hairline.
    const float border =
        style.border_width > 0.0F ? std::max(1.0F, snap(style.border_width, scale_)) : 0.0F;
    const Color fill = style.fill.premultiplied();
    const Color border_color = style.border.premultiplied();
    push_box({
        .rect = {x0, y0, x1 - x0, y1 - y0},
        .radii = {style.radius.top_left * scale_, style.radius.top_right * scale_,
                  style.radius.bottom_right * scale_, style.radius.bottom_left * scale_},
        .fill = {fill.r, fill.g, fill.b, fill.a},
        .border_color = {border_color.r, border_color.g, border_color.b, border_color.a},
        .params = {border, 0.0F},
    });
}

void Renderer::draw_shadow(const Rect& rect, const Corners& radius, float blur, Color color) {
    if (!gl_ || rect.empty() || blur <= 0.0F) {
        return;
    }
    const Color premultiplied = color.premultiplied();
    push_box({
        .rect = {rect.x * scale_, rect.y * scale_, rect.width * scale_, rect.height * scale_},
        .radii = {radius.top_left * scale_, radius.top_right * scale_, radius.bottom_right * scale_,
                  radius.bottom_left * scale_},
        .fill = {premultiplied.r, premultiplied.g, premultiplied.b, premultiplied.a},
        .border_color = {0.0F, 0.0F, 0.0F, 0.0F},
        .params = {0.0F, blur * scale_},
    });
}

void Renderer::draw_image(const Texture& texture, const Rect& rect, const Corners& radius,
                          float opacity) {
    if (!gl_ || !texture.valid() || rect.empty() || opacity <= 0.0F) {
        return;
    }
    // Snapped like boxes, so that an image and the box behind it share their edges.
    const float x0 = snap(rect.x, scale_);
    const float y0 = snap(rect.y, scale_);
    const float x1 = snap(rect.right(), scale_);
    const float y1 = snap(rect.bottom(), scale_);
    if (x1 <= x0 || y1 <= y0) {
        return;
    }
    flush();  // paint order: what is pending goes first
    const ImageInstance instance{
        .rect = {x0, y0, x1 - x0, y1 - y0},
        .radii = {radius.top_left * scale_, radius.top_right * scale_, radius.bottom_right * scale_,
                  radius.bottom_left * scale_},
        .opacity = opacity,
    };
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, texture.id());
    gl_->images.draw(&instance, 1, sizeof(ImageInstance), view_width_, view_height_);
    touch(x0 - 1.0F, y0 - 1.0F, x1 + 1.0F, y1 + 1.0F, hash_of(instance, mix(3, texture.serial())));
}

void Renderer::draw_sunburst_sectors(float center_x, float center_y,
                                     std::span<const SunburstSectorDraw> sectors, float opacity) {
    if (!gl_ || sectors.empty() || opacity <= 0.0F) {
        return;
    }
    const float cx = center_x * scale_;
    const float cy = center_y * scale_;
    constexpr float kAaPx = 0.65F;
    std::vector<SunburstInstance> batch;
    batch.reserve(std::min(sectors.size(), kMaxInstancesPerDraw));
    float max_outer = 0.0F;
    std::uint64_t hash = mix(4, hash_of(cx));
    hash = mix(hash, hash_of(cy));

    flush();  // paint order: what is pending goes first
    const auto emit = [&] {
        if (batch.empty()) {
            return;
        }
        gl_->sunburst.draw(batch.data(), batch.size(), sizeof(SunburstInstance), view_width_,
                           view_height_);
        batch.clear();
    };

    for (const SunburstSectorDraw& sector : sectors) {
        if (sector.outer_radius <= sector.inner_radius || sector.sweep_angle <= 0.0F) {
            continue;
        }
        const float inner_r = std::max(0.0F, sector.inner_radius * scale_);
        const float outer_r = sector.outer_radius * scale_;
        max_outer = std::max(max_outer, outer_r);
        const float pad = outer_r + 2.0F;
        const SunburstInstance instance{
            .rect = {cx - pad, cy - pad, pad * 2.0F, pad * 2.0F},
            .center_radii = {cx, cy, inner_r, outer_r},
            .angles_border = {sector.start_angle, sector.sweep_angle,
                              std::max(0.0F, sector.border_width * scale_), kAaPx},
            .fill = {sector.fill.r, sector.fill.g, sector.fill.b, sector.fill.a * opacity},
            .border = {sector.border.r, sector.border.g, sector.border.b,
                       sector.border.a * opacity},
        };
        hash = hash_of(instance, hash);
        batch.push_back(instance);
        if (batch.size() == kMaxInstancesPerDraw) {
            emit();
        }
    }
    emit();
    if (max_outer > 0.0F) {
        const float pad = max_outer + 2.0F;
        touch(cx - pad, cy - pad, cx + pad, cy + pad, hash);
    }
}

float Renderer::draw_text(std::string_view utf8, float x, float y, float size, Color color,
                          float max_width, Ellipsis ellipsis, Typeface typeface) {
    const TextLayout& layout = fonts_.layout(utf8, size, scale_, max_width, ellipsis, typeface);
    draw_layout(layout, x, y, color);
    return layout.width / scale_;
}

float Renderer::draw_text_runs(std::string_view utf8, float x, float y, float size, Color color,
                               std::span<const ColorRun> runs, float max_width, Ellipsis ellipsis,
                               Typeface typeface) {
    const TextLayout& layout = fonts_.layout(utf8, size, scale_, max_width, ellipsis, typeface);
    draw_layout(layout, x, y, color, runs);
    return layout.width / scale_;
}

void Renderer::draw_layout(const TextLayout& layout, float x, float y, Color color,
                           std::span<const ColorRun> runs) {
    if (!gl_) {
        return;
    }
    // Glyph origins snap to whole pixels: bitmaps then map 1:1 onto the screen.
    const float origin_x = snap(x, scale_);
    const float baseline = snap(y, scale_) + std::round(layout.ascent);
    const Color premultiplied = color.premultiplied();
    const auto size_64 = static_cast<std::uint32_t>(std::lround(layout.pixel_size * 64.0F));
    // The colour of the glyph from byte cluster: the run holding it, else color.
    const auto colour_of = [&](std::uint32_t cluster) {
        const auto after = std::ranges::upper_bound(runs, cluster, {}, &ColorRun::start);
        if (after == runs.begin() || cluster >= std::prev(after)->end) {
            return premultiplied;
        }
        return std::prev(after)->color.premultiplied();
    };

    for (const ShapedGlyph& glyph : layout.glyphs) {
        const GlyphKey key{glyph.font, glyph.glyph, size_64};
        auto it = gl_->entries.find(key);
        if (it == gl_->entries.end()) {
            it = gl_->entries.emplace(key, rasterize(glyph, layout.pixel_size)).first;
        }
        const GlyphEntry& entry = it->second;
        if (entry.width == 0) {
            continue;  // blank glyph (space) or failed raster
        }
        const float gx = std::round(origin_x + glyph.x) + static_cast<float>(entry.left);
        const float gy = std::round(baseline + glyph.y) - static_cast<float>(entry.top);
        const Color shade = runs.empty() ? premultiplied : colour_of(glyph.cluster);
        push_glyph({
            .rect = {gx, gy, static_cast<float>(entry.width), static_cast<float>(entry.height)},
            .uv = entry.uv,
            .color = {shade.r, shade.g, shade.b, shade.a},
            .kind = entry.color ? 1.0F : 0.0F,
        });
    }
}

// Rasterizes a glyph into its atlas. When an atlas is full, pending glyphs are drawn and that
// atlas starts over, grown once if it was still small: simple, and rare.
Renderer::GlyphEntry Renderer::rasterize(const ShapedGlyph& glyph, float pixel_size) {
    const GlyphBitmap bitmap = fonts_.rasterize(glyph.font, glyph.glyph, pixel_size);
    GlyphEntry entry{.left = bitmap.left, .top = bitmap.top, .color = bitmap.color};
    if (bitmap.width <= 0 || bitmap.height <= 0 || bitmap.pixels.empty()) {
        return entry;
    }
    if (bitmap.color && !gl_->color_atlas) {
        gl_->color_atlas =
            std::make_unique<GlyphAtlas>(GL_RGBA8, GL_RGBA, 4, gl_->max_texture_size);
    }
    GlyphAtlas& atlas = bitmap.color ? *gl_->color_atlas : gl_->coverage_atlas;
    if (!atlas.fits_bitmap(bitmap.width, bitmap.height, bitmap.pixels.size())) {
        return entry;  // larger than the largest atlas or malformed buffer
    }
    std::int32_t x = 0;
    std::int32_t y = 0;
    if (!atlas.insert(bitmap.width, bitmap.height, bitmap.pixels.data(), bitmap.pixels.size(), x,
                      y)) {
        if (atlas.size() > 0) {
            log::debug("glyph atlas full: flushing and starting over");
            flush();
            ++atlas_resets_;
            std::erase_if(gl_->entries,
                          [&](const auto& item) { return item.second.color == bitmap.color; });
        }
        atlas.clear();
        if (!atlas.insert(bitmap.width, bitmap.height, bitmap.pixels.data(), bitmap.pixels.size(),
                          x, y)) {
            return entry;  // larger than the whole atlas or GPU out of memory
        }
    }
    const auto atlas_size = static_cast<float>(atlas.size());
    entry.width = bitmap.width;
    entry.height = bitmap.height;
    entry.uv = {static_cast<float>(x) / atlas_size, static_cast<float>(y) / atlas_size,
                static_cast<float>(x + bitmap.width) / atlas_size,
                static_cast<float>(y + bitmap.height) / atlas_size};
    return entry;
}

void Renderer::push_box(const BoxInstance& instance) {
    // A shadow reaches three sigmas out; every edge a pixel of antialiasing.
    const float reach = (3.0F * instance.params[1]) + 1.0F;
    touch(instance.rect[0] - reach, instance.rect[1] - reach,
          instance.rect[0] + instance.rect[2] + reach, instance.rect[1] + instance.rect[3] + reach,
          hash_of(instance, 1));
    if (!glyphs_.empty()) {
        flush();  // keep paint order between text and boxes
    }
    boxes_.push_back(instance);
    if (boxes_.size() == kMaxInstancesPerDraw) {
        flush();
    }
}

void Renderer::push_glyph(const GlyphInstance& instance) {
    touch(instance.rect[0], instance.rect[1], instance.rect[0] + instance.rect[2],
          instance.rect[1] + instance.rect[3], hash_of(instance, mix(2, atlas_resets_)));
    if (!boxes_.empty()) {
        flush();
    }
    glyphs_.push_back(instance);
    if (glyphs_.size() == kMaxInstancesPerDraw) {
        flush();
    }
}

void Renderer::push_clip(const Rect& rect) {
    if (!gl_) {
        return;
    }
    flush();
    clips_.push_back(clips_.empty() ? rect : clips_.back().intersect(rect));
    apply_clip();
}

void Renderer::pop_clip() {
    if (!gl_) {
        return;
    }
    if (clips_.empty()) {
        log::warn("renderer: pop_clip without push_clip");
        return;
    }
    flush();
    clips_.pop_back();
    apply_clip();
}

void Renderer::apply_clip() {
    if (clips_.empty()) {
        glDisable(GL_SCISSOR_TEST);
        return;
    }
    const Rect& clip = clips_.back();
    const auto x0 = static_cast<GLint>(snap(clip.x, scale_));
    const auto y0 = static_cast<GLint>(snap(clip.y, scale_));
    const auto x1 = static_cast<GLint>(snap(clip.right(), scale_));
    const auto y1 = static_cast<GLint>(snap(clip.bottom(), scale_));
    clip_px_ = {x0, y0, x1, y1};
    glEnable(GL_SCISSOR_TEST);
    // GL's scissor origin is the bottom-left corner.
    glScissor(view_x_ + x0, buffer_height_ - view_y_ - y1, std::max(0, x1 - x0),
              std::max(0, y1 - y0));
}

void Renderer::flush() {
    if (!gl_) {
        boxes_.clear();
        glyphs_.clear();
        return;
    }
    if (!boxes_.empty()) {
        gl_->boxes.draw(boxes_.data(), boxes_.size(), sizeof(BoxInstance), view_width_,
                        view_height_);
        boxes_.clear();
    }
    if (!glyphs_.empty()) {
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, gl_->coverage_atlas.texture());
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, gl_->color_atlas ? gl_->color_atlas->texture() : 0);
        glActiveTexture(GL_TEXTURE0);
        gl_->glyphs.draw(glyphs_.data(), glyphs_.size(), sizeof(GlyphInstance), view_width_,
                         view_height_);
        glyphs_.clear();
    }
}

std::size_t Renderer::atlas_bytes() noexcept { return GlyphAtlas::total_bytes_used(); }

}  // namespace nordend::ui
