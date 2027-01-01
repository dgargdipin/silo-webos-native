#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "ui/element.hpp"
#include "ui/text_engine.hpp"

namespace ui {

// Text geometry for the 5x7 bitmap font, in whole pixels. The font is
// monospaced, so every code point occupies one advance.
inline constexpr int kDefaultTextScale = 3;

int textAdvance(int scale);     // horizontal pen step per code point
int textLineHeight(int scale);  // vertical pen step per line

// UTF-8 decode. Every byte that cannot start or continue a sequence becomes
// one U+FFFD, so no sequence is ever split mid-way.
std::vector<char32_t> decodeUtf8(std::string_view text);
// Decode one code point at `i` and advance `i`; allocation-free for paint.
char32_t nextUtf8(std::string_view text, std::size_t& i);

// Width in pixels of one unwrapped line.
int measureTextWidth(std::string_view text, int scale);

// Greedy wrap at maxWidth pixels, breaking between words (and between code
// points inside a word too long for a line). A maxWidth narrower than one
// glyph returns the text unwrapped: clipping stays the painter's decision.
std::vector<std::string> wrapText(std::string_view text, int maxWidth, int scale);

// The text unchanged when it fits, otherwise the longest fitting prefix plus
// U+2026. Empty when not even the ellipsis fits.
std::string ellipsizeText(std::string_view text, int maxWidth, int scale);

// Glyph row runs for text drawn at (x, y), in paint order; each run is
// intersected with `clip` and empty runs are dropped. Newlines start a new
// line one textLineHeight below.
std::vector<Rect> textRunRects(std::string_view text, int x, int y, int scale, Rect clip);

// Same layout rules over a real face: advances come from ui::TextEngine in
// whole pixels, so a wrapped line never exceeds maxWidth (a single code point
// wider than maxWidth gets its own line; clipping stays the painter's call).
int measureTextWidth(const TextEngine& engine, std::string_view text, int px = 0,
                     FontWeight weight = FontWeight::Regular);
std::vector<std::string> wrapText(const TextEngine& engine, std::string_view text, int maxWidth,
                                  int px = 0, FontWeight weight = FontWeight::Regular);
std::string ellipsizeText(const TextEngine& engine, std::string_view text, int maxWidth,
                          int px = 0, FontWeight weight = FontWeight::Regular);

} // namespace ui
