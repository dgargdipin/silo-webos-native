#pragma once

#include <array>
#include <span>
#include <string>
#include <vector>

#include "ui/paint.hpp"

namespace platform {

// Batched GLES2 SDF painter using two focused shader programs:
//  - surface program (fast mediump, zero icon branching) for hero backdrops,
//    rounded cover art, frosted glass pills, gradients, borders & drop shadows
//  - icon program (tiny SDF quads only) for resolution-independent vector icons
class GlesShellPainter {
public:
    GlesShellPainter() = default;
    ~GlesShellPainter();
    GlesShellPainter(const GlesShellPainter&) = delete;
    GlesShellPainter& operator=(const GlesShellPainter&) = delete;

    bool init();
    void draw(int width, int height, std::span<const ui::PaintRect> paint);

private:
    struct Texture {
        std::weak_ptr<const ui::Image> owner;
        unsigned name;
    };
    unsigned texture(const std::shared_ptr<const ui::Image>& image, int& uploadsLeft);
    // Surface vertex (24 floats):
    //  0: pos (2)      2: color (4)     6: color2 (4)
    // 10: local (4)   14: shape (4)    18: border (4)   22: crop (2)
    // Wait: borderWidth rides in crop? No, 25 floats keeps everything explicit & clean!
    std::vector<Texture> textures_;
    std::vector<std::array<float, 25>> vertices_;
    // Icon vertex (11 floats): pos (2), uv (2), color (4), iconId (1), minDim (1), pad (1)
    std::vector<std::array<float, 11>> iconVertices_;
    unsigned int program_ = 0;
    unsigned int iconProgram_ = 0;
    int coverUniform_ = -1;
};

bool readGlesFramePng(int width, int height, std::string& pngOut);

} // namespace platform
