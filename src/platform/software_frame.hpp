#pragma once

#include <cstdint>
#include <span>
#include <vector>

#include "ui/paint.hpp"

namespace platform {

// Minimal RGBA8 reference rasterizer (row-major, top-left origin). Paints
// the command list in order with opaque source-over, clipped to the frame.
// The GLES shell painter must produce the same logical result on device.
std::vector<uint8_t> rasterizeFrame(const std::vector<ui::PaintCommand>& commands,
                                   int width, int height);

// Same painter over the shell paint list (no copy for the device/host path).
std::vector<uint8_t> rasterizeShell(int width, int height,
                                   std::span<const ui::PaintRect> paint);

} // namespace platform
