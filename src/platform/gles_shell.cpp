#include "platform/gles_shell.hpp"

#include <array>
#include <vector>
#include <cstdio>
#include <cstring>

#include <GLES2/gl2.h>

#include "platform/frame_png.hpp"

namespace platform {
namespace {

unsigned buildShader(GLenum type, const char* src) {
    unsigned s = glCreateShader(type);
    glShaderSource(s, 1, &src, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char buf[512];
        glGetShaderInfoLog(s, sizeof(buf), nullptr, buf);
        std::fprintf(stderr, "silo-gles-shell: shader log: %s\n", buf);
    }
    return s;
}

constexpr const char* kVert =
    "attribute vec2 pos; attribute vec3 color; varying vec3 vColor;\n"
    "void main(){ vColor = color; gl_Position = vec4(pos, 0.0, 1.0); }\n";
constexpr const char* kFrag =
    "precision mediump float; varying vec3 vColor;\n"
    "void main(){ gl_FragColor = vec4(vColor, 1.0); }\n";

} // namespace

GlesShellPainter::~GlesShellPainter() {
    if (program_) glDeleteProgram(program_);
}

bool GlesShellPainter::init() {
    if (program_) return true;
    program_ = glCreateProgram();
    glAttachShader(program_, buildShader(GL_VERTEX_SHADER, kVert));
    glAttachShader(program_, buildShader(GL_FRAGMENT_SHADER, kFrag));
    glBindAttribLocation(program_, 0, "pos");
    glBindAttribLocation(program_, 1, "color");
    glLinkProgram(program_);
    GLint linked = 0;
    glGetProgramiv(program_, GL_LINK_STATUS, &linked);
    if (!linked) {
        char buf[512];
        glGetProgramInfoLog(program_, sizeof(buf), nullptr, buf);
        std::fprintf(stderr, "silo-gles-shell: program log: %s\n", buf);
        glDeleteProgram(program_);
        program_ = 0;
        return false;
    }
    return true;
}

void GlesShellPainter::draw(int width, int height, std::span<const ui::PaintRect> paint) {
    if (width <= 0 || height <= 0 || !init()) return;
    std::vector<std::array<float, 5>> verts;
    verts.reserve(paint.size() * 6);
    auto push = [&](float x, float y, const ui::Rgb& c) {
        verts.push_back({x, y, c.r / 255.0f, c.g / 255.0f, c.b / 255.0f});
    };
    for (const ui::PaintRect& r : paint) {
        if (r.rect.w <= 0 || r.rect.h <= 0) continue;
        const float x0 = -1.0f + 2.0f * r.rect.x / width;
        const float x1 = -1.0f + 2.0f * (r.rect.x + r.rect.w) / width;
        const float yTop = 1.0f - 2.0f * r.rect.y / height;
        const float yBot = 1.0f - 2.0f * (r.rect.y + r.rect.h) / height;
        push(x0, yTop, r.color);
        push(x1, yTop, r.color);
        push(x0, yBot, r.color);
        push(x1, yTop, r.color);
        push(x1, yBot, r.color);
        push(x0, yBot, r.color);
    }
    if (verts.empty()) return;
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_DITHER);
    glUseProgram(program_);
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 5 * sizeof(float), verts.data());
    // Byte offset to the color field: `verts.data() + 2` would advance two
    // whole vertices, not two floats.
    glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 5 * sizeof(float),
                          reinterpret_cast<const void*>(
                              reinterpret_cast<const char*>(verts.data()) + 2 * sizeof(float)));
    glDrawArrays(GL_TRIANGLES, 0, (GLsizei)verts.size());
    glDisableVertexAttribArray(0);
    glDisableVertexAttribArray(1);
}

bool readGlesFramePng(int width, int height, std::string& pngOut) {
    if (width <= 0 || height <= 0) return false;
    glFinish();
    std::vector<uint8_t> bottomUp((size_t)width * height * 4);
    glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, bottomUp.data());
    if (glGetError() != GL_NO_ERROR) return false;
    std::vector<uint8_t> topDown(bottomUp.size());
    const size_t stride = (size_t)width * 4;
    for (int y = 0; y < height; ++y)
        std::memcpy(&topDown[(size_t)y * stride], &bottomUp[(size_t)(height - 1 - y) * stride], stride);
    pngOut = encodePng(topDown, width, height);
    return !pngOut.empty();
}

} // namespace platform
