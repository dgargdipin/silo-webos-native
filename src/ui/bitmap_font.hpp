#pragma once

#include <cstdint>

namespace ui {

// Minimal 5x7 bitmap font shared by the GLES text quad and the software
// shell paint. Rows are 5-bit MSB-first (bit 4 = leftmost column).
inline constexpr int kBitmapGlyphW = 5;
inline constexpr int kBitmapGlyphH = 7;

// 7 row masks for c, or nullptr for characters outside the set.
const std::uint8_t* bitmapGlyph(char c);

} // namespace ui
