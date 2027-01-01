#include "platform/gles_text.hpp"

#include <cstdio>

#include <GLES2/gl2.h>

namespace platform {
namespace {

unsigned buildShader(GLenum type, const char* src) {
    unsigned shader = glCreateShader(type);
    glShaderSource(shader, 1, &src, nullptr);
    glCompileShader(shader);
    GLint ok = 0;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512];
        glGetShaderInfoLog(shader, sizeof(log), nullptr, log);
        std::fprintf(stderr, "silo-gles-text: shader log: %s\n", log);
    }
    return shader;
}

// 8 floats per vertex: position, atlas texcoord, colour.
constexpr int kFloatsPerVertex = 8;
constexpr int kFloatsPerStride = kFloatsPerVertex * (int)sizeof(float);

constexpr const char* kVert =
    "attribute vec2 pos; attribute vec2 uv; attribute vec4 color;\n"
    "varying vec2 vUv; varying vec4 vColor;\n"
    "void main(){ vUv = uv; vColor = color; gl_Position = vec4(pos, 0.0, 1.0); }\n";
constexpr const char* kFrag =
    "precision mediump float; uniform sampler2D atlas;\n"
    "varying vec2 vUv; varying vec4 vColor;\n"
    "void main(){ gl_FragColor = vec4(vColor.rgb, vColor.a * texture2D(atlas, vUv).a); }\n";

} // namespace

GlesTextPainter::~GlesTextPainter() {
    if (vbo_) glDeleteBuffers(1, &vbo_);
    if (texture_) glDeleteTextures(1, &texture_);
    if (program_) glDeleteProgram(program_);
}

bool GlesTextPainter::init() {
    if (program_ && vbo_) return true;
    if (!vbo_) {
        glGenBuffers(1, &vbo_);
        if (!vbo_) return false;
    }
    if (program_) return true;
    program_ = glCreateProgram();
    glAttachShader(program_, buildShader(GL_VERTEX_SHADER, kVert));
    glAttachShader(program_, buildShader(GL_FRAGMENT_SHADER, kFrag));
    glBindAttribLocation(program_, 0, "pos");
    glBindAttribLocation(program_, 1, "uv");
    glBindAttribLocation(program_, 2, "color");
    glLinkProgram(program_);
    GLint linked = 0;
    glGetProgramiv(program_, GL_LINK_STATUS, &linked);
    if (!linked) {
        char log[512];
        glGetProgramInfoLog(program_, sizeof(log), nullptr, log);
        std::fprintf(stderr, "silo-gles-text: program log: %s\n", log);
        glDeleteProgram(program_);
        program_ = 0;
        return false;
    }
    sampler_ = glGetUniformLocation(program_, "atlas");
    return true;
}

bool GlesTextPainter::sync(const ui::GlyphAtlas& atlas) {
    const ui::CoverageSurface& sheet = atlas.sheet();
    if (sheet.width <= 0 || sheet.height <= 0 || sheet.pixels.empty()) return false;
    if (uploaded_ && revision_ == atlas.revision() && atlasWidth_ == sheet.width &&
        atlasHeight_ == sheet.height)
        return true;
    if (texture_ == 0) {
        glGenTextures(1, &texture_);
        if (texture_ == 0) return false;
    }
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, texture_);
    // Cells have no padding: nearest sampling keeps a neighbour's ink out of a
    // cell edge, and the quad is exactly one pixel per texel.
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    int y0 = 0, y1 = 0;
    if (uploaded_ && atlasWidth_ == sheet.width && atlasHeight_ == sheet.height &&
        atlas.dirtyRowsSince(revision_, y0, y1)) {
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, y0, sheet.width, y1 - y0, GL_ALPHA,
                        GL_UNSIGNED_BYTE,
                        sheet.pixels.data() + std::size_t(y0) * std::size_t(sheet.stride));
    } else {
        glTexImage2D(GL_TEXTURE_2D, 0, GL_ALPHA, sheet.width, sheet.height, 0, GL_ALPHA,
                     GL_UNSIGNED_BYTE, sheet.pixels.data());
    }
    if (glGetError() != GL_NO_ERROR) return false;
    revision_ = atlas.revision();
    atlasWidth_ = sheet.width;
    atlasHeight_ = sheet.height;
    uploaded_ = true;
    return true;
}

void GlesTextPainter::flush() {
    if (vertices_.empty()) return;
    glBufferData(GL_ARRAY_BUFFER,
                 static_cast<GLsizeiptr>(vertices_.size() * sizeof(float)),
                 vertices_.data(), GL_STREAM_DRAW);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, kFloatsPerStride, nullptr);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, kFloatsPerStride,
                          reinterpret_cast<const void*>(2 * sizeof(float)));
    glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, kFloatsPerStride,
                          reinterpret_cast<const void*>(4 * sizeof(float)));
    glDrawArrays(GL_TRIANGLES, 0, (GLsizei)(vertices_.size() / kFloatsPerVertex));
    vertices_.clear();
}

void GlesTextPainter::draw(int width, int height, std::span<const ui::GlyphQuad> glyphs) {
    if (width <= 0 || height <= 0 || glyphs.empty() || texture_ == 0 || !init()) return;

    glDisable(GL_DEPTH_TEST);
    glDisable(GL_DITHER);
    glEnable(GL_BLEND);
    // Keep destination framebuffer alpha intact on opaque UI surfaces and
    // composite cleanly over transparent video overlays on webOS Wayland.
    glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, texture_);
    glUseProgram(program_);
    if (sampler_ >= 0) glUniform1i(sampler_, 0);
    glBindBuffer(GL_ARRAY_BUFFER, vbo_);
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glEnableVertexAttribArray(2);

    vertices_.reserve(vertices_.size() + glyphs.size() * 6 * kFloatsPerVertex);
    // Batch all glyphs that fit inside their clip rect into ONE draw call
    // (scissor disabled), only switching scissor for glyphs that truly clip.
    bool scissorOn = false;
    ui::Rect clip{0, 0, -1, -1};
    glDisable(GL_SCISSOR_TEST);
    const float invW = 2.0f / float(width);
    const float invH = 2.0f / float(height);
    const float invAtlasW = 1.0f / float(atlasWidth_);
    const float invAtlasH = 1.0f / float(atlasHeight_);
    for (const ui::GlyphQuad& quad : glyphs) {
        if (quad.dest.w <= 0 || quad.dest.h <= 0) continue;
        const bool needsClip =
            quad.dest.x < quad.clip.x || quad.dest.y < quad.clip.y ||
            quad.dest.x + quad.dest.w > quad.clip.x + quad.clip.w ||
            quad.dest.y + quad.dest.h > quad.clip.y + quad.clip.h;
        if (!needsClip) {
            if (scissorOn) {
                flush();
                glDisable(GL_SCISSOR_TEST);
                scissorOn = false;
            }
        } else if (!scissorOn || !(quad.clip == clip)) {
            flush();
            clip = quad.clip;
            glEnable(GL_SCISSOR_TEST);
            glScissor(clip.x, height - (clip.y + clip.h), clip.w, clip.h);
            scissorOn = true;
        }
        const float gx = float(quad.dest.x) + quad.offsetX;
        const float gy = float(quad.dest.y) + quad.offsetY;
        const float x0 = -1.0f + gx * invW;
        const float x1 = -1.0f + (gx + float(quad.dest.w)) * invW;
        const float yTop = 1.0f - gy * invH;
        const float yBot = 1.0f - (gy + float(quad.dest.h)) * invH;
        const float u0 = quad.source.x * invAtlasW;
        const float u1 = (quad.source.x + quad.source.w) * invAtlasW;
        const float v0 = quad.source.y * invAtlasH;
        const float v1 = (quad.source.y + quad.source.h) * invAtlasH;
        const float r = quad.color.r * (1.0f / 255.0f);
        const float g = quad.color.g * (1.0f / 255.0f);
        const float b = quad.color.b * (1.0f / 255.0f);
        const float a = quad.alpha * (1.0f / 255.0f);
        const float qv[6 * kFloatsPerVertex] = {
            x0, yTop, u0, v0, r, g, b, a,
            x1, yTop, u1, v0, r, g, b, a,
            x0, yBot, u0, v1, r, g, b, a,
            x1, yTop, u1, v0, r, g, b, a,
            x1, yBot, u1, v1, r, g, b, a,
            x0, yBot, u0, v1, r, g, b, a,
        };
        vertices_.insert(vertices_.end(), qv, qv + 6 * kFloatsPerVertex);
    }
    flush();
    glDisable(GL_SCISSOR_TEST);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glDisableVertexAttribArray(0);
    glDisableVertexAttribArray(1);
    glDisableVertexAttribArray(2);
}

} // namespace platform
