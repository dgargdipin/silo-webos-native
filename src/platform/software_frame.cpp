#include "platform/software_frame.hpp"

#include <algorithm>

namespace platform {

std::vector<uint8_t> rasterizeFrame(const std::vector<ui::PaintCommand>& commands,
                                   int width, int height) {
    const int w = std::max(0, width);
    const int h = std::max(0, height);
    std::vector<uint8_t> pixels((size_t)w * h * 4, 0); // transparent
    for (const ui::PaintCommand& cmd : commands) {
        const int x0 = std::clamp(cmd.rect.x, 0, w);
        const int y0 = std::clamp(cmd.rect.y, 0, h);
        const int x1 = std::clamp(cmd.rect.x + cmd.rect.w, 0, w);
        const int y1 = std::clamp(cmd.rect.y + cmd.rect.h, 0, h);
        for (int y = y0; y < y1; ++y) {
            for (int x = x0; x < x1; ++x) {
                uint8_t* px = &pixels[((size_t)y * w + x) * 4];
                px[0] = cmd.color.r;
                px[1] = cmd.color.g;
                px[2] = cmd.color.b;
                px[3] = 255; // opaque fill
            }
        }
    }
    return pixels;
}

} // namespace platform
