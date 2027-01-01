#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "ui/element.hpp"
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

// Every character the atlas is prewarmed with: ASCII printable plus common
// UI punctuation (bullet, middle dot, en-dash, ellipsis, U+FFFD).
inline constexpr std::string_view kPrewarmCharacters =
    " !\"#$%&'()*+,-./0123456789:;<=>?@ABCDEFGHIJKLMNOPQRSTUVWXYZ[\\]^_`"
    "abcdefghijklmnopqrstuvwxyz{|}~"
    "\xC2\xB7"     // U+00B7 middle dot
    "\xE2\x80\x93" // U+2013 en dash
    "\xE2\x80\xA2" // U+2022 bullet
    "\xE2\x80\xA6" // U+2026 ellipsis
    "\xEF\xBF\xBD"; // U+FFFD replacement

// FreeType-backed rasterizer supporting up to five static font weights
// (Regular, Medium, SemiBold, Bold, ExtraBold) plus kerning inside one bounded
// 2-zone GlyphAtlas keyed by (face, pixelSize, glyphIndex).
class TextEngine {
public:
    static constexpr std::size_t kWeightCount = 5;

    TextEngine();
    ~TextEngine();
    TextEngine(const TextEngine&) = delete;
    TextEngine& operator=(const TextEngine&) = delete;

    // Loads exactly `path` as the primary (Regular) face. False when missing
    // or invalid: another face is never substituted.
    bool setFontFile(std::string_view path);

    // First existing `fileName` under `searchPath`.
    bool setFontInSearchPath(std::string_view fileName,
                             const std::vector<std::string>& searchPath);

    // Loads the bundled Inter v4.1 static font family (Regular/Medium/SemiBold/
    // Bold/ExtraBold) from the first matching directory in `searchPath`.
    // Individual missing weights gracefully fall back to the loaded primary face.
    bool setFontFamilyInSearchPath(const std::vector<std::string>& searchPath);

    // Loads a single explicit companion weight face. Returns false without
    // disturbing the primary face if `path` is missing or unusable.
    bool setWeightFontFile(FontWeight weight, std::string_view path);

    void setPixelSize(int px);
    void setDpi(int dpi);

    bool ready() const { return face_ != nullptr; }
    bool hasRealWeight(FontWeight weight) const;
    const std::string& fontPath() const { return fontPath_; }
    const std::string& error() const { return error_; }
    const GlyphAtlas& atlas() const { return atlas_; }
    std::size_t rasterizations() const { return rasterizations_; }

    int glyphAdvance(char32_t codepoint, int px = 0,
                     FontWeight weight = FontWeight::Regular) const;

    // Kerning adjustment in whole pixels between `prev` and `curr`.
    int kerning(char32_t prev, char32_t curr, int px = 0,
                FontWeight weight = FontWeight::Regular) const;

    const GlyphCell* glyph(char32_t codepoint, int px = 0,
                           FontWeight weight = FontWeight::Regular) const;

    TextMetrics metrics(int px = 0, FontWeight weight = FontWeight::Regular) const;
    TextMetrics measureUtf8(std::string_view text, int px = 0,
                            FontWeight weight = FontWeight::Regular) const;

    RenderedText renderUtf8(std::string_view text, int maxWidth, RenderFlags flags,
                            int px = 0, FontWeight weight = FontWeight::Regular) const;

    void beginFrame() const { atlas_.beginFrame(); }
    void endFrame() const { atlas_.endFrame(); }

private:
    struct GlyphLookup {
        const GlyphCell* cell = nullptr;
        bool missing = false;
        std::string error;
    };

    static std::size_t weightIndex(FontWeight weight);
    FT_FaceRec_* faceFor(FontWeight weight) const;
    bool initLibrary();
    bool loadFace(const std::string& path);
    bool loadWeightFace(FontWeight weight, const std::string& path);
    bool applySize(FT_FaceRec_* face, int px) const;
    bool ensureSize(FontWeight weight, int px) const;
    int resolveSize(int px) const { return px > 0 ? px : pixelSize_; }
    void fail(std::string message);
    void unload();
    void resetCache();
    void prewarm(std::string_view text);
    void prewarmWeightSize(std::string_view text, int px, FontWeight weight);
    void populateFaceTables(std::size_t idx, FT_FaceRec_* face);
    GlyphLookup lookupGlyph(char32_t codepoint, int px, FontWeight weight) const;

    FT_LibraryRec_* library_ = nullptr;
    FT_FaceRec_* face_ = nullptr;
    std::array<FT_FaceRec_*, kWeightCount> weightFaces_{};
    mutable std::array<int, kWeightCount> activeSizes_{};
    std::array<bool, kWeightCount> hasKerning_{};
    // O(1) ASCII glyph-index table per loaded face (avoids FT_Get_Char_Index).
    std::array<std::array<std::uint32_t, 128>, kWeightCount> asciiGlyphIndex_{};
    // O(1) cached ASCII advances + TextMetrics per (face*, px).
    struct SizeMetricsCache {
        TextMetrics metrics;
        std::array<std::int16_t, 128> asciiAdvance;
        SizeMetricsCache() { asciiAdvance.fill(-1); }
    };
    mutable std::unordered_map<std::uint64_t, SizeMetricsCache> sizeCache_;
    bool hasFamily_ = false;
    int pixelSize_ = 20;
    mutable int activePixelSize_ = 0;
    int dpi_ = 72;
    std::string fontPath_;
    std::string error_;

    mutable GlyphAtlas atlas_;
    mutable std::size_t rasterizations_ = 0;
};

} // namespace ui
