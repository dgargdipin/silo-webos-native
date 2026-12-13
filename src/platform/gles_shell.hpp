#pragma once

#include <span>
#include <string>

#include "ui/paint.hpp"

namespace platform {

// Batched GLES2 rectangle painter for the shell paint list. Assumes an EGL
// context is current on the calling thread; init()/draw() must run there.
class GlesShellPainter {
public:
    GlesShellPainter() = default;
    ~GlesShellPainter();
    GlesShellPainter(const GlesShellPainter&) = delete;
    GlesShellPainter& operator=(const GlesShellPainter&) = delete;

    bool init();
    void draw(int width, int height, std::span<const ui::PaintRect> paint);

private:
    unsigned int program_ = 0;
};

// Read back the current GL framebuffer as a top-down PNG. Caller must have
// rendered into the bound framebuffer (no swap) on the current context.
bool readGlesFramePng(int width, int height, std::string& pngOut);

} // namespace platform
