#pragma once

#include <cstdint>

namespace ui {

// 5x7 bitmap font shared by the GLES text quad and the software shell paint.
// Rows are 5-bit MSB-first (bit 4 = leftmost column).
inline constexpr int kBitmapGlyphW = 5;
inline constexpr int kBitmapGlyphH = 7;

// Code points the font carries an intentional glyph for beyond printable
// ASCII: the ellipsis text layout appends, and the stand-in for everything
// else so a missing glyph stays visible instead of vanishing.
inline constexpr std::uint32_t kEllipsisCodepoint = 0x2026;
inline constexpr std::uint32_t kReplacementCodepoint = 0xFFFD;

// 7 row masks for `codepoint`, never null: printable ASCII (0x20..0x7E) has
// its own glyph, any other code point (including a stray high byte cast from
// char) returns the replacement glyph.
const std::uint8_t* bitmapGlyph(std::uint32_t codepoint);

} // namespace ui
