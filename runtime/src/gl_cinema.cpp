#include "gl_cinema.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>

#include "OpenGLSupport.h"
#include "runtime_internal.hpp"

namespace melonDS {
extern int FfccTranslucentDepth;  // (third_party/CMakeLists.txt: the depth given to post() has the translucent polygons)
}

namespace ntr {

namespace {

#ifdef __ANDROID__
constexpr const char* kHeader = "#version 300 es\nprecision highp float;\nprecision highp sampler2D;\n";
#else
constexpr const char* kHeader = "#version 330 core\n";
#endif

// A triangle over the whole picture.
constexpr const char* kVertex = R"(
out vec2 uv;
void main() {
    vec2 p = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));
    uv = p;
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
)";

// Depth of field, both programs': the depth in focus is the nearest of nine around the point in focus (uFocusPoint:
// what the camera looks at, the train, Link, or what moves there, set_focus_point). The game draws with the DS's
// w-buffer: the depth goes with the distance, so |1 - focus / d| is how far out of focus a pixel is (thin lens:
// |w - w_focus| / w). In front of the depth in focus is the foreground (near), behind it the background.
constexpr const char* kCommon = R"(
uniform sampler2D uDepth;
uniform sampler2D uFocus;  // the depth in focus, eased from frame to frame (kFocusFragment), packed in a pixel's bytes
uniform vec2 uFocusPoint;

float unpack_depth(vec4 c) { return dot(c, vec4(1.0, 1.0 / 255.0, 1.0 / 65025.0, 1.0 / 16581375.0)); }
vec4 pack_depth(float v) {
    vec4 e = fract(clamp(v, 0.0, 0.9999999) * vec4(1.0, 255.0, 65025.0, 16581375.0));
    return e - e.yzww * vec4(1.0 / 255.0, 1.0 / 255.0, 1.0 / 255.0, 0.0);
}

// The depth at the point in focus this frame: the nearest of nine around it.
float focus_here() {
    float focus = 1.0;
    for (int y = -1; y <= 1; y++)
        for (int x = -1; x <= 1; x++)
            focus = min(focus, texture(uDepth, uFocusPoint + vec2(float(x) * 0.04, float(y) * 0.05)).r);
    return focus;
}

float focus_depth() { return unpack_depth(texelFetch(uFocus, ivec2(0, 0), 0)); }

float coc(float d, float focus) {
    if (d >= 0.99999) return 1.0;  // (nothing drawn: the far plane)
    return clamp(abs(1.0 - focus / max(d, 1e-6)) * 1.6 - 0.12, 0.0, 1.0);
}

// The foreground's blur only (0 at and behind the depth in focus).
float near_coc(float d, float focus) { return d < focus ? coc(d, focus) : 0.0; }
)";

// The depth in focus (one pixel): towards the depth at the point in focus by uRate of the way (in proportion: a
// focus pull, as fast from 2 to 4 units as from 20 to 40), from the one the frame before had (uPrevFocus).
constexpr const char* kFocusFragment = R"(
out vec4 color;
uniform sampler2D uPrevFocus;
uniform float uRate;

void main() {
    float now = max(focus_here(), 1e-6);
    float was = max(unpack_depth(texelFetch(uPrevFocus, ivec2(0, 0), 0)), 1e-6);
    color = pack_depth(uRate >= 1.0 ? now : exp(mix(log(was), log(now), uRate)));
}
)";

// The foreground's tiles: each pixel of this small picture is the largest foreground blur in its tile of the picture
// (uTile pixels square, at least the largest blur), from 4 x 4 depths across it.
constexpr const char* kTileFragment = R"(
in vec2 uv;
out vec4 color;
uniform vec2 uTileUv;   // a tile, in the picture's 0-1

void main() {
    float focus = focus_depth();
    vec2 corner = floor(uv / uTileUv) * uTileUv;
    float near = 0.0;
    for (int y = 0; y < 4; y++)
        for (int x = 0; x < 4; x++)
            near = max(near, near_coc(texture(uDepth, corner + (vec2(x, y) + 0.5) / 4.0 * uTileUv).r, focus));
    color = vec4(near, 0.0, 0.0, 1.0);
}
)";

// The blur, in two layers.
// The background (each pixel's own blur): 24 taps on a spiral as wide as the pixel's blur, each only if its own blur
// reaches this pixel (a sharp subject does not smear over the background behind it), and only the 3D's own pixels
// (alpha 0 is no 3D there).
// The foreground over it: a blurred object in front spreads past its edges, over what is behind it, even over a sharp
// subject (a lens does so): 24 taps as wide as the largest foreground blur around (the tiles, 3 x 3), each a foreground
// pixel whose blur reaches this one; their colour laid over the background by how much of the disc they cover. Then
// the bars. The alpha is the pixel's own: the 2D compositor uses it.
constexpr const char* kFragment = R"(
in vec2 uv;
out vec4 color;
uniform sampler2D uColor;
uniform sampler2D uTiles;  // the foreground's largest blur, a tile a pixel
uniform vec2 uTileUv;
uniform vec2 uTexel;
uniform float uRadius;   // the largest blur, in pixels (0: none)
uniform float uBar;      // each bar's height, as a fraction of the picture
uniform int uHasDepth;
uniform int uDebug;      // (ST_DOF_DEBUG: 1 how out of focus each pixel is, white = most; 2 the depth; 3 the focus;
                         //  4 the foreground's reach; 5 none; each with the point in focus, red)
const float golden = 2.39996323;

void main() {
    if (uv.y < uBar || uv.y > 1.0 - uBar) {
        color = vec4(0.0, 0.0, 0.0, 1.0);
        return;
    }
    vec4 c = texture(uColor, uv);
    if (uRadius <= 0.0 || uHasDepth == 0) {
        color = c;
        return;
    }
    float focus = focus_depth();
    float d = texture(uDepth, uv).r;
    float own = coc(d, focus);
    float reach = 0.0;  // the largest foreground blur that can reach here
    for (int y = -1; y <= 1; y++)
        for (int x = -1; x <= 1; x++)
            reach = max(reach, texture(uTiles, uv + vec2(x, y) * uTileUv).r);
    if (uDebug != 0) {
        if (length((uv - uFocusPoint) * vec2(1.0, 0.6)) < 0.008) {  // (the point in focus)
            color = vec4(1.0, 0.0, 0.0, 1.0);
            return;
        }
        if (uDebug == 5) {
            color = c;
            return;
        }
        color = uDebug == 1 ? vec4(vec3(own), 1.0) : uDebug == 2 ? vec4(d, fract(d * 16.0), fract(d * 256.0), 1.0)
              : uDebug == 3 ? vec4(vec3(focus), 1.0) : vec4(reach, own, 0.0, 1.0);
        return;
    }

    // The background: this pixel's own blur.
    vec3 back = c.rgb;
    if (own * uRadius >= 0.5) {
        vec3 sum = c.rgb * max(c.a, 0.001);
        float weight = max(c.a, 0.001);
        for (int i = 1; i <= 24; i++) {
            float t = sqrt(float(i) / 24.0);
            float a = float(i) * golden;
            vec2 o = vec2(cos(a), sin(a)) * t * uRadius * own;
            vec2 p = uv + o * uTexel;
            vec4 s = texture(uColor, p);
            float sc = coc(texture(uDepth, p).r, focus);
            float w = clamp(sc * uRadius - length(o) + 1.0, 0.0, 1.0) * step(0.002, s.a);
            sum += s.rgb * w;
            weight += w;
        }
        back = sum / weight;
    }

    // The foreground over it. Each tap stands for 1/24 of the disc searched (`wide` across); a foreground pixel spreads
    // its colour over its own disc (`sc` across), so it covers this pixel by (wide / sc)^2 of a tap's share: inside a
    // blurred object the cover is whole, at its edge about half, fading out a blur's width past it.
    vec3 result = back;
    float wide = reach * uRadius;
    if (wide >= 0.5) {
        vec3 sum = vec3(0.0);
        float taps = 0.0, cover = 0.0;
        for (int i = 0; i < 24; i++) {
            float t = sqrt((float(i) + 0.5) / 24.0);
            float a = float(i) * golden + 0.7;
            vec2 o = vec2(cos(a), sin(a)) * t * wide;
            vec2 p = uv + o * uTexel;
            vec4 s = texture(uColor, p);
            float sc = near_coc(texture(uDepth, p).r, focus) * uRadius;
            float w = clamp(sc - length(o) + 1.0, 0.0, 1.0) * step(0.002, s.a) * step(0.5, sc);
            sum += s.rgb * w;
            taps += w;
            cover += w * min(wide * wide / max(sc * sc, 1.0), 4.0);
        }
        if (taps > 0.0) result = mix(back, sum / taps, clamp(cover / 24.0, 0.0, 1.0));
    }
    color = vec4(result, c.a);
}
)";

GLuint compile(GLenum type, const char* common, const char* body) {
    const GLuint s = glCreateShader(type);
    const char* parts[3] = {kHeader, common, body};
    glShaderSource(s, 3, parts, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char msg[1024] = {};
        glGetShaderInfoLog(s, sizeof msg, nullptr, msg);
        log("cinema: shader: %s\n", msg);
        glDeleteShader(s);
        return 0;
    }
    return s;
}

// A program of the triangle over the picture and `fragment`; 0 if it does not build.
GLuint link(const char* fragment) {
    const GLuint vs = compile(GL_VERTEX_SHADER, "", kVertex), fs = compile(GL_FRAGMENT_SHADER, kCommon, fragment);
    if (!vs || !fs) {
        if (vs) glDeleteShader(vs);
        if (fs) glDeleteShader(fs);
        return 0;
    }
    const GLuint program = glCreateProgram();
    glAttachShader(program, vs);
    glAttachShader(program, fs);
    glLinkProgram(program);
    glDeleteShader(vs);
    glDeleteShader(fs);
    GLint ok = 0;
    glGetProgramiv(program, GL_LINK_STATUS, &ok);
    if (!ok) {
        log("cinema: the shader did not link\n");
        glDeleteProgram(program);
        return 0;
    }
    return program;
}

GLuint make_texture(int w, int h, GLint filter) {
    GLuint t = 0;
    glGenTextures(1, &t);
    glBindTexture(GL_TEXTURE_2D, t);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    return t;
}

}  // namespace

GlCinema::~GlCinema() { release(); }

void GlCinema::release() {
    if (program_) glDeleteProgram(program_);
    if (tile_program_) glDeleteProgram(tile_program_);
    if (vao_) glDeleteVertexArrays(1, &vao_);
    if (fb_) glDeleteFramebuffers(1, &fb_);
    if (copy_fb_) glDeleteFramebuffers(1, &copy_fb_);
    if (copy_tex_) glDeleteTextures(1, &copy_tex_);
    if (tile_tex_) glDeleteTextures(1, &tile_tex_);
    if (focus_program_) glDeleteProgram(focus_program_);
    if (focus_tex_[0]) glDeleteTextures(2, focus_tex_);
    program_ = tile_program_ = focus_program_ = vao_ = fb_ = copy_fb_ = copy_tex_ = tile_tex_ = 0;
    focus_tex_[0] = focus_tex_[1] = 0;
    w_ = h_ = tile_w_ = tile_h_ = 0;
}

bool GlCinema::frame(bool cutscene) {
    const auto want = [&](int mode) { return mode == 2 || (mode == 1 && cutscene) ? 1.0f : 0.0f; };
    const float step = 1.0f / 30.0f;  // (half a second in or out)
    const float bars = bars_, dof = dof_;
    const auto toward = [&](float v, float to) { return v < to ? std::min(to, v + step) : std::max(to, v - step); };
    bars_ = toward(bars_, want(bars_mode));
    dof_ = toward(dof_, want(dof_mode));
    // (Smoke, steam: translucent, the DS keeps the depth of what is behind them; for the blur, their own.)
    melonDS::FfccTranslucentDepth = dof_ > 0 ? 1 : 0;
    return bars_ != bars || dof_ != dof;
}

bool GlCinema::ensure(int w, int h, int tile) {
    if (failed_) return false;
    if (!program_) {
        program_ = link(kFragment);
        tile_program_ = link(kTileFragment);
        focus_program_ = link(kFocusFragment);
        if (!program_ || !tile_program_ || !focus_program_) {
            failed_ = true;
            return false;
        }
        glGenVertexArrays(1, &vao_);
        glGenFramebuffers(1, &fb_);
        glGenFramebuffers(1, &copy_fb_);
        focus_tex_[0] = make_texture(1, 1, GL_NEAREST);
        focus_tex_[1] = make_texture(1, 1, GL_NEAREST);
        focus_fresh_ = true;
    }
    if (w != w_ || h != h_) {
        if (copy_tex_) glDeleteTextures(1, &copy_tex_);
        copy_tex_ = make_texture(w, h, GL_LINEAR);
        w_ = w, h_ = h;
    }
    const int tw = (w + tile - 1) / tile, th = (h + tile - 1) / tile;
    if (tw != tile_w_ || th != tile_h_) {
        if (tile_tex_) glDeleteTextures(1, &tile_tex_);
        tile_tex_ = make_texture(tw, th, GL_NEAREST);
        tile_w_ = tw, tile_h_ = th;
    }
    return true;
}

void GlCinema::post(unsigned color, unsigned depth, int w, int h, int scale) {
    if (!active() || w <= 0 || h <= 0) return;
    // The GL state the 3D renderer and the compositor after it rely on.
    GLint fb_draw = 0, fb_read = 0, program = 0, vao = 0, tex0 = 0, tex1 = 0, tex2 = 0, tex3 = 0, active_tex = 0;
    GLint viewport[4] = {}, sampler0 = 0, sampler1 = 0, sampler2 = 0, sampler3 = 0;
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &fb_draw);
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &fb_read);
    glGetIntegerv(GL_CURRENT_PROGRAM, &program);
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &vao);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &active_tex);
    glGetIntegerv(GL_VIEWPORT, viewport);
    glActiveTexture(GL_TEXTURE0);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &tex0);
    glGetIntegerv(GL_SAMPLER_BINDING, &sampler0);
    glActiveTexture(GL_TEXTURE1);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &tex1);
    glGetIntegerv(GL_SAMPLER_BINDING, &sampler1);
    glActiveTexture(GL_TEXTURE2);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &tex2);
    glGetIntegerv(GL_SAMPLER_BINDING, &sampler2);
    glActiveTexture(GL_TEXTURE3);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &tex3);
    glGetIntegerv(GL_SAMPLER_BINDING, &sampler3);
    const GLboolean depth_test = glIsEnabled(GL_DEPTH_TEST), stencil_test = glIsEnabled(GL_STENCIL_TEST),
                    blend = glIsEnabled(GL_BLEND), scissor = glIsEnabled(GL_SCISSOR_TEST);

    const float dof_ease = dof_ * dof_ * (3 - 2 * dof_);
    const float radius = depth ? 5.0f * float(std::max(scale, 1)) * dof_ease : 0.0f;
    // (A tile at least as wide as the largest blur: the 3 x 3 tiles around a pixel hold all that can reach it.)
    const int tile = std::max(8, int(std::ceil(5.0f * float(std::max(scale, 1)))));
    if (radius <= 0) focus_fresh_ = true;
    if (ensure(w, h, tile)) {
        glDisable(GL_SCISSOR_TEST);
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_STENCIL_TEST);
        glDisable(GL_BLEND);
        glColorMaski(0, GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glBindVertexArray(vao_);
        const GLenum attachment = GL_COLOR_ATTACHMENT0;
        const float tile_u = float(tile) / float(w), tile_v = float(tile) / float(h);
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, depth);
        glBindSampler(1, 0);
        if (radius > 0) {
            // The depth in focus.
            glBindFramebuffer(GL_FRAMEBUFFER, fb_);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, focus_tex_[focus_cur_], 0);
            glDrawBuffers(1, &attachment);
            glViewport(0, 0, 1, 1);
            glActiveTexture(GL_TEXTURE3);
            glBindTexture(GL_TEXTURE_2D, focus_tex_[1 - focus_cur_]);
            glBindSampler(3, 0);
            glUseProgram(focus_program_);
            glUniform1i(glGetUniformLocation(focus_program_, "uDepth"), 1);
            glUniform1i(glGetUniformLocation(focus_program_, "uPrevFocus"), 3);
            glUniform2f(glGetUniformLocation(focus_program_, "uFocusPoint"), focus_x_, focus_y_);
            glUniform1f(glGetUniformLocation(focus_program_, "uRate"), focus_fresh_ ? 1.0f : 0.12f);
            glDrawArrays(GL_TRIANGLES, 0, 3);
            glBindTexture(GL_TEXTURE_2D, focus_tex_[focus_cur_]);
            focus_cur_ = 1 - focus_cur_;
            focus_fresh_ = false;
            // The foreground's tiles.
            glBindFramebuffer(GL_FRAMEBUFFER, fb_);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tile_tex_, 0);
            glDrawBuffers(1, &attachment);
            glViewport(0, 0, tile_w_, tile_h_);
            glUseProgram(tile_program_);
            glUniform1i(glGetUniformLocation(tile_program_, "uDepth"), 1);
            glUniform1i(glGetUniformLocation(tile_program_, "uFocus"), 3);
            glUniform2f(glGetUniformLocation(tile_program_, "uFocusPoint"), focus_x_, focus_y_);
            glUniform2f(glGetUniformLocation(tile_program_, "uTileUv"), tile_u, tile_v);
            glDrawArrays(GL_TRIANGLES, 0, 3);
        }
        // The picture as it is, to read from while writing over it.
        glBindFramebuffer(GL_READ_FRAMEBUFFER, copy_fb_);
        glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, color, 0);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fb_);
        glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, copy_tex_, 0);
        glBlitFramebuffer(0, 0, w, h, 0, 0, w, h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        // Back into the picture, through the effects.
        glBindFramebuffer(GL_FRAMEBUFFER, fb_);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, color, 0);
        glDrawBuffers(1, &attachment);
        glViewport(0, 0, w, h);
        glUseProgram(program_);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, copy_tex_);
        glBindSampler(0, 0);
        glActiveTexture(GL_TEXTURE2);
        glBindTexture(GL_TEXTURE_2D, tile_tex_);
        glBindSampler(2, 0);
        glUniform1i(glGetUniformLocation(program_, "uColor"), 0);
        glUniform1i(glGetUniformLocation(program_, "uDepth"), 1);
        glUniform1i(glGetUniformLocation(program_, "uTiles"), 2);
        glUniform1i(glGetUniformLocation(program_, "uFocus"), 3);
        glUniform2f(glGetUniformLocation(program_, "uTileUv"), tile_u, tile_v);
        glUniform2f(glGetUniformLocation(program_, "uFocusPoint"), focus_x_, focus_y_);
        glUniform2f(glGetUniformLocation(program_, "uTexel"), 1.0f / float(w), 1.0f / float(h));
        // The bars: down to 2.39:1 (2:1 on a 4:3 picture), eased.
        const float aspect = float(w) / float(h), target = aspect >= 1.6f ? 2.39f : 2.0f;
        const float ease = bars_ * bars_ * (3 - 2 * bars_);
        glUniform1f(glGetUniformLocation(program_, "uBar"), std::max(0.0f, (1.0f - aspect / target) / 2) * ease);
        glUniform1f(glGetUniformLocation(program_, "uRadius"), radius);
        glUniform1i(glGetUniformLocation(program_, "uHasDepth"), depth ? 1 : 0);
        static const int debug = std::getenv("ST_DOF_DEBUG") ? std::atoi(std::getenv("ST_DOF_DEBUG")) : 0;
        glUniform1i(glGetUniformLocation(program_, "uDebug"), debug);
        glDrawArrays(GL_TRIANGLES, 0, 3);
    }

    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, GLuint(fb_draw));
    glBindFramebuffer(GL_READ_FRAMEBUFFER, GLuint(fb_read));
    glUseProgram(GLuint(program));
    glBindVertexArray(GLuint(vao));
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, GLuint(tex0));
    glBindSampler(0, GLuint(sampler0));
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, GLuint(tex1));
    glBindSampler(1, GLuint(sampler1));
    glActiveTexture(GL_TEXTURE2);
    glBindTexture(GL_TEXTURE_2D, GLuint(tex2));
    glBindSampler(2, GLuint(sampler2));
    glActiveTexture(GL_TEXTURE3);
    glBindTexture(GL_TEXTURE_2D, GLuint(tex3));
    glBindSampler(3, GLuint(sampler3));
    glActiveTexture(GLenum(active_tex));
    glViewport(viewport[0], viewport[1], viewport[2], viewport[3]);
    if (depth_test) glEnable(GL_DEPTH_TEST);
    if (stencil_test) glEnable(GL_STENCIL_TEST);
    if (blend) glEnable(GL_BLEND);
    if (scissor) glEnable(GL_SCISSOR_TEST);
}

}  // namespace ntr
