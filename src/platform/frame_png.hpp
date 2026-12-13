#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace platform {

// Minimal PNG writer: RGBA8, DEFLATE stored blocks (no compression).
// Shared by the EGL screenshot path and the host software shell frame.
std::string encodePng(const std::vector<uint8_t>& rgbaTopDown, int w, int h);
std::string encodeFramePng(std::span<const uint8_t> rgbaTopDown, int w, int h);

} // namespace platform
