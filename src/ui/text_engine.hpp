#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

// FreeType handles stay private: only the rasterizer's own translation unit
// includes ft2build.h, so every caller stays a plain C++20 unit.
struct FT_LibraryRec_;
struct FT_FaceRec_;

namespace ui {

// 8-bit coverage bitmap: one byte per pixel, row-major, 0 = no ink, 255 =
// full ink. Size and stride are both explicit so an uploader never guesses.
struct CoverageSurface {
    int width = 0;
    int height = 0;
    int stride = 0;
    std::vector<std::uint8_t> pixels;

    std::uint8_t at(int x, int y) const;
};

struct TextMetrics {
    int width = 0;      // advance width of the widest line
    int height = 0;     // lines * lineHeight
    int ascent = 0;     // pixels above the baseline
    int descent = 0;    // pixels below the baseline
    int lineHeight = 0; // baseline to baseline
};

struct RenderFlags {
    bool wrap = false;     // greedy break at spaces inside maxWidth
    bool ellipsis = false; // cut overflowing lines and end them with U+2026
};

struct RenderedText {
    CoverageSurface coverage;
    std::vector<int> lineAdvances; // pen width of each line, pixels
    int missingGlyphs = 0;         // code points the face has no glyph for
    bool ok = false;               // false: see `error`, never paint this
    std::string error;
};

// FreeType-backed rasterizer for one real font face. Not thread safe: one
// engine belongs to one painter (FreeType faces carry mutable glyph state).
//
// Deterministic by construction: the same font file, pixel size, DPI and text
// produce byte-identical coverage. Load flags are pinned (native hinting, no
// auto-hinter, no embedded bitmaps) and pens advance in whole pixels, so no
// subpixel positioning can drift between runs.
class TextEngine {
public:
    TextEngine();
    ~TextEngine();
    TextEngine(const TextEngine&) = delete;
    TextEngine& operator=(const TextEngine&) = delete;

    // Loads exactly `path`. False, and the engine stays unusable, when the
    // file is missing or not a usable font: another face is never substituted.
    bool setFontFile(std::string_view path);

    // First existing `fileName` under `searchPath`, so the packaged app can
    // name a font without hard-coding its install directory. False (ready()
    // false) when no directory holds it.
    bool setFontInSearchPath(std::string_view fileName,
                             const std::vector<std::string>& searchPath);

    // Em size in pixels is pixelSize * dpi / 72, so with the default 72 DPI
    // pixelSize is the em height in pixels.
    void setPixelSize(int px);
    void setDpi(int dpi);

    bool ready() const { return face_ != nullptr; }
    const std::string& fontPath() const { return fontPath_; }
    const std::string& error() const { return error_; }

    // Whole-pixel pen advance of one code point. Invalid UTF-8 never reaches
    // here (decodeUtf8 yields U+FFFD); an absent glyph advances as the face's
    // .notdef box would be drawn.
    int glyphAdvance(char32_t codepoint) const;

    // Geometry of `text` (lines split on '\n'), no rasterization.
    TextMetrics measureUtf8(std::string_view text) const;

    // Rasterize `text`. Invalid UTF-8 decodes to U+FFFD, coverage is clipped
    // to the returned surface, and `missingGlyphs` reports code points the
    // face cannot draw (they are still drawn as .notdef, never left blank).
    RenderedText renderUtf8(std::string_view text, int maxWidth, RenderFlags flags) const;

private:
    bool initLibrary();
    bool loadFace(const std::string& path);
    bool applySize();
    void fail(std::string message);
    void unload();
    TextMetrics metrics() const;

    FT_LibraryRec_* library_ = nullptr;
    FT_FaceRec_* face_ = nullptr;
    int pixelSize_ = 20;
    int dpi_ = 72;
    std::string fontPath_;
    std::string error_;
};

} // namespace ui
