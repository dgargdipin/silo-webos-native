// Host-only Mesa golden driver for the V1 playback composite: clears fully
// transparent, draws the UI overlay rects and the subtitle overlay, and leaves
// no hello pixels behind. check_playback_goldens.py asserts the written PNGs.
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#include <GLES2/gl2.h>

#include "platform/frame_png.hpp"
#include "platform/gles_shell.hpp"
#include "platform/mesa_context.hpp"
#include "platform/surface.hpp"

namespace {

constexpr int kWidth = 1920;
constexpr int kHeight = 1080;

// A hello/shell frame uses a full-canvas marker so any survivor is visible.
const ui::Rgb kHelloMarker{0x12, 0x34, 0x56};

// UI overlay rects drawn over the video plane (OSD bar + status chip).
const std::vector<ui::PaintRect> kUiRects = {
    {ui::Rect{100, 100, 200, 60}, ui::Rgb{0x20, 0x40, 0x60}},
    {ui::Rect{1500, 900, 300, 80}, ui::Rgb{0x60, 0x40, 0x20}},
};

// Subtitle bitmap quad: a solid white 300x20 bitmap stretched to 600x40.
constexpr ui::Rect kSubtitleRect{660, 980, 600, 40};
constexpr int kSubtitleW = 300;
constexpr int kSubtitleH = 20;

void clearTransparent() {
    glClearColor(platform::kPlaybackClearR / 255.0f, platform::kPlaybackClearG / 255.0f,
                 platform::kPlaybackClearB / 255.0f, 0.0f);
    glClear(GL_COLOR_BUFFER_BIT);
}

bool writeFrame(const std::filesystem::path& path) {
    std::string png;
    if (!platform::readGlesFramePng(kWidth, kHeight, png) || png.empty()) return false;
    std::ofstream out(path, std::ios::binary);
    out.write(png.data(), (std::streamsize)png.size());
    return out.good();
}

unsigned buildShader(GLenum type, const char* src) {
    unsigned s = glCreateShader(type);
    glShaderSource(s, 1, &src, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char buf[512];
        glGetShaderInfoLog(s, sizeof(buf), nullptr, buf);
        std::fprintf(stderr, "silo-playback-golden: shader log: %s\n", buf);
    }
    return s;
}

// Solid-white RGBA bitmap drawn with the same clip-space geometry Surface uses,
// so the golden pins the subtitle overlay to its exact pixel rect.
class SubtitleQuad {
public:
    ~SubtitleQuad() {
        if (texture_) glDeleteTextures(1, &texture_);
        if (program_) glDeleteProgram(program_);
    }
    bool init() {
        static constexpr char kVert[] =
            "attribute vec2 pos; attribute vec2 uv; varying vec2 vUv;\n"
            "void main(){ vUv = uv; gl_Position = vec4(pos, 0.0, 1.0); }\n";
        static constexpr char kFrag[] =
            "precision mediump float; varying vec2 vUv; uniform sampler2D tex;\n"
            "void main(){ gl_FragColor = texture2D(tex, vUv); }\n";
        program_ = glCreateProgram();
        glAttachShader(program_, buildShader(GL_VERTEX_SHADER, kVert));
        glAttachShader(program_, buildShader(GL_FRAGMENT_SHADER, kFrag));
        glBindAttribLocation(program_, 0, "pos");
        glBindAttribLocation(program_, 1, "uv");
        glLinkProgram(program_);
        GLint linked = 0;
        glGetProgramiv(program_, GL_LINK_STATUS, &linked);
        if (!linked) return false;
        glGenTextures(1, &texture_);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, texture_);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        const std::vector<uint8_t> white((size_t)kSubtitleW * kSubtitleH * 4, 255);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, kSubtitleW, kSubtitleH, 0, GL_RGBA,
                     GL_UNSIGNED_BYTE, white.data());
        return true;
    }
    void draw() const {
        const platform::ClipRect q =
            platform::clipRect(kSubtitleRect.x, kSubtitleRect.y, kSubtitleRect.w, kSubtitleRect.h,
                               kWidth, kHeight);
        const float verts[] = {q.x0, q.y0, q.x1, q.y0, q.x0, q.y1, q.x1, q.y1};
        const float uvs[] = {0, 1, 1, 1, 0, 0, 1, 0};
        glEnable(GL_BLEND);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        glUseProgram(program_);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, texture_);
        glEnableVertexAttribArray(0);
        glEnableVertexAttribArray(1);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, verts);
        glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 0, uvs);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        glDisableVertexAttribArray(0);
        glDisableVertexAttribArray(1);
        glDisable(GL_BLEND);
    }

private:
    unsigned program_ = 0;
    unsigned texture_ = 0;
};

} // namespace

int main(int argc, char** argv) {
    std::filesystem::path outDir;
    for (int i = 1; i + 1 < argc; ++i)
        if (std::string(argv[i]) == "--out") outDir = argv[i + 1];
    if (outDir.empty()) {
        std::cerr << "usage: silo_playback_golden --out DIR\n";
        return 2;
    }
    std::filesystem::create_directories(outDir);

    platform::MesaContext context;
    platform::GlesShellPainter painter;
    SubtitleQuad subtitle;
    if (!context.init(kWidth, kHeight) || !painter.init() || !subtitle.init()) {
        std::cerr << "mesa playback backend unavailable\n";
        return 1;
    }
    std::cout << "renderer=" << context.renderer() << "\n";

    clearTransparent();
    bool ok = writeFrame(outDir / "playback-clear.png");

    clearTransparent();
    painter.draw(kWidth, kHeight, kUiRects);
    ok = writeFrame(outDir / "playback-overlay.png") && ok;

    // A hello frame must not survive the playback composite.
    const std::vector<ui::PaintRect> hello = {
        ui::PaintRect{ui::Rect{0, 0, kWidth, kHeight}, kHelloMarker}};
    painter.draw(kWidth, kHeight, hello);
    clearTransparent();
    painter.draw(kWidth, kHeight, kUiRects);
    ok = writeFrame(outDir / "playback-after-hello.png") && ok;

    clearTransparent();
    painter.draw(kWidth, kHeight, kUiRects);
    subtitle.draw();
    ok = writeFrame(outDir / "playback-subtitle.png") && ok;

    if (!ok) {
        std::cerr << "playback golden driver: frame write failed\n";
        return 1;
    }
    std::cout << "wrote playback goldens to " << outDir << "\n";
    return 0;
}
