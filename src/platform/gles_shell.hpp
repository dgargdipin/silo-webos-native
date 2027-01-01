#pragma once

#include <array>
#include <chrono>
#include <memory>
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
    struct PendingUpload {
        std::weak_ptr<const ui::Image> owner;
        unsigned name = 0;
        int nextRow = 0;
        int width = 0;
        int height = 0;
        bool hasRgba = false;
    };
    unsigned texture(const std::shared_ptr<const ui::Image>& image, int& uploadsLeft);
    std::vector<Texture> textures_;
    std::vector<PendingUpload> pendingUploads_;
    std::vector<std::array<float, 25>> vertices_;
    // Lean Cover vertex (14 floats): pos(2), local(4), tex(2), shape(4), rgb(2? -> 3+1):
    // pos(2), color(4), local(4), shape(4) [r, hasTex, focusAmt, borderAlpha], tex(2) = 16 floats.
    std::vector<std::array<float, 16>> coverVertices_;
    // Icon vertex (11 floats): pos (2), uv (2), color (4), iconId (1), minDim (1), pad (1)
    std::vector<std::array<float, 11>> iconVertices_;
    unsigned int program_ = 0;
    unsigned int heroProgram_ = 0;
    unsigned int coverProgram_ = 0;
    unsigned int iconProgram_ = 0;
    unsigned int vbo_ = 0;
    int coverUniform_ = -1;
    int glassUniform_ = -1;
    int heroCurrTexUniform_ = -1;
    int heroPriorTexUniform_ = -1;
    int heroCurrXformUniform_ = -1;
    int heroPriorXformUniform_ = -1;
    int heroCurrColorUniform_ = -1;
    int heroPriorColorUniform_ = -1;
    int heroFlagsUniform_ = -1;
    int coverTexUniform_ = -1;
    std::shared_ptr<const ui::Image> frost_, previousFrost_;
    // Smooth GPU hero backdrop crossfade state (340 ms cubic ease-out).
    std::shared_ptr<const ui::Image> prevHeroImage_;
    ui::Rgb prevHeroColor_{44, 78, 108};
    std::shared_ptr<const ui::Image> currHeroImage_;
    ui::Rgb currHeroColor_{44, 78, 108};
    bool hasHeroState_ = false;
    std::chrono::steady_clock::time_point heroFadeStart_{};
};

bool readGlesFramePng(int width, int height, std::string& pngOut);

} // namespace platform
