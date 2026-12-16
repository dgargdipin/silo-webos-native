#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "ui/glyph_atlas.hpp"

// FreeType handles stay private: only the rasterizer's own translation unit
// includes ft2build.h, so every caller stays a plain C++20 unit.
struct FT_LibraryRec_;
struct FT_FaceRec_;

namespace ui {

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

// Every character the atlas is prewarmed with: ASCII printable (labels, the
// whole timeline digit set 0-9 with ':' and '.', transport captions) plus the
// bullet the M2 status line uses, the ellipsis clipping inserts, and U+FFFD
// standing in for invalid UTF-8. A frame of ordinary UI text therefore
// rasterizes nothing.
inline constexpr std::string_view kPrewarmCharacters =
    " !\"#$%&'()*+,-./0123456789:;<=>?@ABCDEFGHIJKLMNOPQRSTUVWXYZ[\\]^_`"
    "abcdefghijklmnopqrstuvwxyz{|}~"
    "\xE2\x80\xA2" // U+2022 bullet
    "\xE2\x80\xA6" // U+2026 ellipsis
    "\xEF\xBF\xBD"; // U+FFFD replacement

// FreeType-backed rasterizer for one real font face. Not thread safe: one
// engine belongs to one painter (FreeType faces carry mutable glyph state).
//
// Deterministic by construction: the same font file, pixel size, DPI and text
// produce byte-identical coverage. Load flags are pinned (native hinting, no
// auto-hinter, no embedded bitmaps) and pens advance in whole pixels, so no
// subpixel positioning can drift between runs.
//
// Rasterization is cached: every glyph lives in one bounded GlyphAtlas keyed by
// face, pixel size and glyph index, and the cached cell carries the advance. A
// warm run never calls into FreeType (`rasterizations()` stays put), and the
// same sheet is what a textured painter draws from.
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
    // pixelSize is the em height in pixels. This is the default size used by
    // the single-size calls below; the multi-size entry points take an
    // explicit pixel size and share the same atlas keyed by (face, size,
    // glyph), so switching roles never clears or invalidates another size.
    void setPixelSize(int px);
    void setDpi(int dpi);

    bool ready() const { return face_ != nullptr; }
    const std::string& fontPath() const { return fontPath_; }
    const std::string& error() const { return error_; }

    // The retained glyph cache: the sheet a textured painter uploads, and the
    // cells that place each cached glyph.
    const GlyphAtlas& atlas() const { return atlas_; }

    // FreeType rasterizations performed since construction. A warm frame
    // reports the same number before and after: the atlas answered instead.
    std::size_t rasterizations() const { return rasterizations_; }

    // Whole-pixel pen advance of one code point. Invalid UTF-8 never reaches
    // here (decodeUtf8 yields U+FFFD); an absent glyph advances as the face's
    // .notdef box would be drawn. A cached glyph answers from the atlas; a miss
    // loads the outline without rasterizing it. `px` 0 means the default size.
    int glyphAdvance(char32_t codepoint, int px = 0) const;

    // Cached cell for one code point at an explicit size (rasterized on first
    // use, metrics and advance included), or null when the face cannot draw it.
    // `glyphAdvance` and `glyph` share the one size-bucketed cache.
    const GlyphCell* glyph(char32_t codepoint, int px = 0) const;

    // Line box for a size: ascent, descent, lineHeight (no text).
    TextMetrics metrics(int px = 0) const;

    // Geometry of `text` (lines split on '\n'), no rasterization.
    TextMetrics measureUtf8(std::string_view text, int px = 0) const;

    // Rasterize `text` from cached glyph coverage at an explicit size. Invalid
    // UTF-8 decodes to U+FFFD, coverage is clipped to the returned surface,
    // and `missingGlyphs` reports code points the face cannot draw (they are
    // still drawn as .notdef, never left blank).
    RenderedText renderUtf8(std::string_view text, int maxWidth, RenderFlags flags,
                            int px = 0) const;

    // Pin/unpin atlas cells for one frame so glyph placements already emitted
    // cannot be invalidated by a miss later in the same frame.
    void beginFrame() const { atlas_.beginFrame(); }
    void endFrame() const { atlas_.endFrame(); }

private:
    struct GlyphLookup {
        const GlyphCell* cell = nullptr;
        bool missing = false; // the face has no glyph: .notdef stands in
        std::string error;    // set only when the glyph cannot be drawn at all
    };

    bool initLibrary();
    bool loadFace(const std::string& path);
    bool applySize(int px) const;
    bool ensureSize(int px) const;
    int resolveSize(int px) const { return px > 0 ? px : pixelSize_; }
    void fail(std::string message);
    void unload();
    void resetCache();
    void prewarm(std::string_view text);
    GlyphLookup lookupGlyph(char32_t codepoint, int px) const;

    FT_LibraryRec_* library_ = nullptr;
    FT_FaceRec_* face_ = nullptr;
    int pixelSize_ = 20;
    mutable int activePixelSize_ = 0;
    int dpi_ = 72;
    std::string fontPath_;
    std::string error_;

    // A cache is a physical detail of a logically const engine (glyphAdvance,
    // measureUtf8 and renderUtf8 are const), so the atlas and its counter are
    // mutable.
    mutable GlyphAtlas atlas_;
    mutable std::size_t rasterizations_ = 0;
};

} // namespace ui
