#pragma once

#include <span>
#include <vector>

#include "ui/glyph_atlas.hpp"
#include "ui/shell_paint.hpp"

namespace platform {

// Textured glyph-quad painter for the UI glyph atlas. The atlas sheet is
// uploaded once per revision (single-channel coverage, nearest filtering, 1:1)
// and every frame after that only streams quads: text is never expanded into
// per-pixel rectangles on the frame thread.
//
// Assumes an EGL context is current on the calling thread. draw() establishes
// its own GLES state (program, texture unit, alpha blending, scissor per clip)
// and leaves blending and scissoring enabled, the same explicit-state contract
// GlesShellPainter follows.
class GlesTextPainter {
public:
    GlesTextPainter() = default;
    ~GlesTextPainter();
    GlesTextPainter(const GlesTextPainter&) = delete;
    GlesTextPainter& operator=(const GlesTextPainter&) = delete;

    // Compiles the program. Called by draw() as needed.
    bool init();
    // Uploads the atlas sheet when its revision changed since the last call, so
    // a warm frame uploads nothing. False when the sheet is empty or the
    // texture could not be created.
    bool sync(const ui::GlyphAtlas& atlas);
    void draw(int width, int height, std::span<const ui::GlyphQuad> glyphs);

private:
    void flush();

    unsigned int program_ = 0;
    unsigned int texture_ = 0;
    unsigned int vbo_ = 0;
    int sampler_ = -1;
    unsigned int revision_ = 0;
    int atlasWidth_ = 0;
    int atlasHeight_ = 0;
    bool uploaded_ = false;
    // Vertex batch (x, y, u, v, r, g, b), reused across frames and quads.
    std::vector<float> vertices_;
};

} // namespace platform
