#include "ui/text_engine.hpp"

#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_OUTLINE_H

#include <algorithm>
#include <filesystem>

#include "ui/text_layout.hpp"

namespace ui {
namespace {

constexpr int kLoadFlags = FT_LOAD_TARGET_NORMAL | FT_LOAD_NO_AUTOHINT | FT_LOAD_NO_BITMAP;

constexpr std::array<const char*, TextEngine::kWeightCount> kInterWeightFiles = {
    "Inter-Regular.ttf",
    "Inter-Medium.ttf",
    "Inter-SemiBold.ttf",
    "Inter-Bold.ttf",
    "Inter-ExtraBold.ttf",
};

int wholePixels(FT_Pos value) { return (int)((value + 32) >> 6); }
int roundUpPixels(FT_Pos value) { return (int)((value + 63) >> 6); }

std::vector<std::string> splitLines(std::string_view text) {
    std::vector<std::string> lines;
    if (text.empty()) return lines;
    std::size_t start = 0;
    for (;;) {
        const std::size_t end = text.find('\n', start);
        lines.emplace_back(text.substr(start, end - start));
        if (end == std::string_view::npos) return lines;
        start = end + 1;
    }
}

void blitGlyph(CoverageSurface& dst, const CoverageSurface& sheet, const GlyphCell& cell, int x,
               int y) {
    for (int row = 0; row < cell.h; ++row) {
        const int dy = y + row;
        if (dy < 0 || dy >= dst.height) continue;
        const std::uint8_t* src = sheet.pixels.data() +
                                  (std::size_t)(cell.y + row) * (std::size_t)sheet.stride +
                                  (std::size_t)cell.x;
        std::uint8_t* out = dst.pixels.data() + (std::size_t)dy * (std::size_t)dst.stride;
        for (int col = 0; col < cell.w; ++col) {
            const int dx = x + col;
            if (dx < 0 || dx >= dst.width) continue;
            out[dx] = std::max(out[dx], src[col]);
        }
    }
}

} // namespace

std::size_t TextEngine::weightIndex(FontWeight weight) {
    switch (weight) {
        case FontWeight::Regular: return 0;
        case FontWeight::Medium: return 1;
        case FontWeight::SemiBold: return 2;
        case FontWeight::Bold: return 3;
        case FontWeight::ExtraBold: return 4;
    }
    return 0;
}

FT_FaceRec_* TextEngine::faceFor(FontWeight weight) const {
    const std::size_t idx = weightIndex(weight);
    if (weightFaces_[idx] != nullptr) return weightFaces_[idx];
    // Nearest heavier/lighter loaded companion before falling back to Regular.
    for (std::size_t step = 1; step < kWeightCount; ++step) {
        if (idx >= step && weightFaces_[idx - step] != nullptr) return weightFaces_[idx - step];
        if (idx + step < kWeightCount && weightFaces_[idx + step] != nullptr)
            return weightFaces_[idx + step];
    }
    return face_;
}

bool TextEngine::hasRealWeight(FontWeight weight) const {
    return weightFaces_[weightIndex(weight)] != nullptr;
}

TextEngine::TextEngine() { initLibrary(); }

TextEngine::~TextEngine() { unload(); }

bool TextEngine::initLibrary() {
    unload();
    FT_Library library = nullptr;
    const FT_Error rc = FT_Init_FreeType(&library);
    if (rc != 0) {
        fail("FT_Init_FreeType failed (" + std::to_string(rc) + ")");
        return false;
    }
    library_ = library;
    return true;
}

void TextEngine::unload() {
    for (FT_FaceRec_*& f : weightFaces_) {
        if (f != nullptr && f != face_) FT_Done_Face(f);
        f = nullptr;
    }
    activeSizes_.fill(0);
    hasKerning_.fill(false);
    for (auto& tbl : asciiGlyphIndex_) tbl.fill(0);
    sizeCache_.clear();
    hasFamily_ = false;
    if (face_ != nullptr) FT_Done_Face(face_);
    face_ = nullptr;
    if (library_ != nullptr) FT_Done_FreeType(library_);
    library_ = nullptr;
    activePixelSize_ = 0;
}

void TextEngine::populateFaceTables(std::size_t idx, FT_FaceRec_* face) {
    if (idx >= kWeightCount) return;
    asciiGlyphIndex_[idx].fill(0);
    hasKerning_[idx] = face != nullptr && FT_HAS_KERNING(face) != 0;
    if (face == nullptr) return;
    for (unsigned cp = 0x20; cp < 128; ++cp) {
        asciiGlyphIndex_[idx][cp] = FT_Get_Char_Index(face, cp);
    }
}

void TextEngine::fail(std::string message) { error_ = std::move(message); }

bool TextEngine::setFontFile(std::string_view path) {
    if (!initLibrary()) return false;
    if (path.empty()) {
        fail("empty font path");
        return false;
    }
    std::error_code ec;
    if (!std::filesystem::is_regular_file(std::filesystem::path(path), ec)) {
        fail("font file not found: " + std::string(path));
        return false;
    }
    return loadFace(std::string(path));
}

bool TextEngine::setFontInSearchPath(std::string_view fileName,
                                     const std::vector<std::string>& searchPath) {
    if (!initLibrary()) return false;
    if (fileName.empty()) {
        fail("empty font file name");
        return false;
    }
    for (const std::string& dir : searchPath) {
        const std::filesystem::path candidate = std::filesystem::path(dir) / fileName;
        std::error_code ec;
        if (std::filesystem::is_regular_file(candidate, ec)) return loadFace(candidate.string());
    }
    fail("font not found: " + std::string(fileName) + " in " +
         std::to_string(searchPath.size()) + " search dir(s)");
    return false;
}

bool TextEngine::setFontFamilyInSearchPath(const std::vector<std::string>& searchPath) {
    if (!initLibrary()) return false;
    std::filesystem::path matchedDir;
    for (const std::string& dir : searchPath) {
        const std::filesystem::path candidate =
            std::filesystem::path(dir) / kInterWeightFiles[0];
        std::error_code ec;
        if (std::filesystem::is_regular_file(candidate, ec)) {
            matchedDir = dir;
            break;
        }
    }
    if (matchedDir.empty()) {
        fail("Inter font family not found in " + std::to_string(searchPath.size()) +
             " search dir(s)");
        return false;
    }
    if (!loadFace((matchedDir / kInterWeightFiles[0]).string())) return false;
    weightFaces_[0] = face_;
    activeSizes_[0] = activePixelSize_;
    hasFamily_ = true;
    constexpr FontWeight kCompanionWeights[] = {
        FontWeight::Medium,
        FontWeight::SemiBold,
        FontWeight::Bold,
        FontWeight::ExtraBold,
    };
    for (std::size_t i = 0; i < std::size(kCompanionWeights); ++i) {
        const std::filesystem::path path = matchedDir / kInterWeightFiles[i + 1];
        std::error_code ec;
        if (std::filesystem::is_regular_file(path, ec)) {
            loadWeightFace(kCompanionWeights[i], path.string());
        }
    }
    resetCache();
    // Prewarm the main UI sizes/weights once at startup so browsing Home,
    // Search & Detail triggers zero mid-navigation glyph rasterizations or
    // atlas growth uploads. All <=32px sizes land in the 1,792-slot tiny zone;
    // headings/titles share the 320-slot medium + 64-slot large zones.
    static constexpr std::string_view kFastAscii =
        " !\"#$%&'()*+,-./0123456789:;<=>?@ABCDEFGHIJKLMNOPQRSTUVWXYZ"
        "abcdefghijklmnopqrstuvwxyz\xC2\xB7\xE2\x80\x93\xE2\x80\xA6";
    static constexpr std::string_view kCompactTitle =
        " 0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz:.-'&";
    static constexpr std::string_view kUpperBadges = " 0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz.%+:-";
    prewarmWeightSize(kUpperBadges, 13, FontWeight::Bold);
    prewarmWeightSize(kUpperBadges, 14, FontWeight::Bold);
    prewarmWeightSize(kFastAscii, 14, FontWeight::Regular);
    prewarmWeightSize(kFastAscii, 16, FontWeight::Bold);
    prewarmWeightSize(kFastAscii, 17, FontWeight::Regular);
    prewarmWeightSize(kFastAscii, 17, FontWeight::Medium);
    prewarmWeightSize(kFastAscii, 18, FontWeight::Medium);
    prewarmWeightSize(kFastAscii, 18, FontWeight::SemiBold);
    prewarmWeightSize(kFastAscii, 19, FontWeight::Regular);
    prewarmWeightSize(kFastAscii, 19, FontWeight::SemiBold);
    prewarmWeightSize(kFastAscii, 20, FontWeight::Regular);
    prewarmWeightSize(kFastAscii, 20, FontWeight::Medium);
    prewarmWeightSize(kFastAscii, 20, FontWeight::SemiBold);
    prewarmWeightSize(kFastAscii, 21, FontWeight::Regular);
    prewarmWeightSize(kFastAscii, 21, FontWeight::Medium);
    prewarmWeightSize(kFastAscii, 21, FontWeight::SemiBold);
    prewarmWeightSize(kFastAscii, 22, FontWeight::Regular);
    prewarmWeightSize(kFastAscii, 22, FontWeight::Medium);
    prewarmWeightSize(kFastAscii, 22, FontWeight::SemiBold);
    prewarmWeightSize("HomeLibrariesCollectionsSourcesEther ", 23, FontWeight::SemiBold);
    prewarmWeightSize(kFastAscii, 24, FontWeight::SemiBold);
    prewarmWeightSize(kCompactTitle, 24, FontWeight::Bold);
    prewarmWeightSize(kCompactTitle, 25, FontWeight::Medium);
    prewarmWeightSize(kCompactTitle, 26, FontWeight::Bold);
    prewarmWeightSize(kCompactTitle, 28, FontWeight::Bold);
    prewarmWeightSize("SILO", 28, FontWeight::ExtraBold);
    prewarmWeightSize(kCompactTitle, 48, FontWeight::ExtraBold);
    prewarmWeightSize("Search", 52, FontWeight::ExtraBold);
    prewarmWeightSize(kCompactTitle, 54, FontWeight::ExtraBold);
    prewarmWeightSize(kCompactTitle, 62, FontWeight::ExtraBold);
    prewarmWeightSize(kCompactTitle, 84, FontWeight::ExtraBold);
    atlas_.reserveFullSheet();
    error_.clear();
    return true;
}

bool TextEngine::setWeightFontFile(FontWeight weight, std::string_view path) {
    if (face_ == nullptr || library_ == nullptr) {
        fail("load primary font before companion weight");
        return false;
    }
    std::error_code ec;
    if (!std::filesystem::is_regular_file(std::filesystem::path(path), ec)) return false;
    if (!loadWeightFace(weight, std::string(path))) return false;
    hasFamily_ = true;
    return true;
}

bool TextEngine::loadWeightFace(FontWeight weight, const std::string& path) {
    const std::size_t idx = weightIndex(weight);
    FT_Face face = nullptr;
    if (FT_New_Face(library_, path.c_str(), 0, &face) != 0) return false;
    if (FT_Select_Charmap(face, FT_ENCODING_UNICODE) != 0) {
        FT_Done_Face(face);
        return false;
    }
    if (weightFaces_[idx] != nullptr && weightFaces_[idx] != face_)
        FT_Done_Face(weightFaces_[idx]);
    weightFaces_[idx] = face;
    activeSizes_[idx] = 0;
    populateFaceTables(idx, face);
    applySize(face, pixelSize_);
    activeSizes_[idx] = pixelSize_;
    return true;
}

bool TextEngine::loadFace(const std::string& path) {
    FT_Face face = nullptr;
    const FT_Error rc = FT_New_Face(library_, path.c_str(), 0, &face);
    if (rc != 0) {
        fail("FT_New_Face failed (" + std::to_string(rc) + "): " + path);
        return false;
    }
    face_ = face;
    if (FT_Select_Charmap(face_, FT_ENCODING_UNICODE) != 0) {
        fail("font has no Unicode charmap: " + path);
        unload();
        return false;
    }
    fontPath_ = path;
    activePixelSize_ = 0;
    if (!applySize(face_, pixelSize_)) {
        unload();
        return false;
    }
    activePixelSize_ = pixelSize_;
    weightFaces_[0] = face_;
    activeSizes_[0] = pixelSize_;
    populateFaceTables(0, face_);
    resetCache();
    error_.clear();
    return true;
}

bool TextEngine::applySize(FT_FaceRec_* face, int px) const {
    if (face == nullptr) return false;
    const int target = std::max(px, 1);
    if (FT_Set_Char_Size(face, 0, (FT_F26Dot6)target * 64, (FT_UInt)dpi_,
                         (FT_UInt)dpi_) != 0) {
        const_cast<TextEngine*>(this)->fail("FT_Set_Char_Size failed at " +
                                            std::to_string(target) + "px/" +
                                            std::to_string(dpi_) + "dpi");
        return false;
    }
    return true;
}

bool TextEngine::ensureSize(FontWeight weight, int px) const {
    FT_FaceRec_* face = faceFor(weight);
    if (face == nullptr) return false;
    const int target = resolveSize(px);
    if (face == face_) {
        if (activePixelSize_ == target) return true;
        if (!applySize(face_, target)) return false;
        activePixelSize_ = target;
        activeSizes_[0] = target;
        return true;
    }
    for (std::size_t i = 0; i < kWeightCount; ++i) {
        if (weightFaces_[i] == face) {
            if (activeSizes_[i] == target) return true;
            if (!applySize(face, target)) return false;
            activeSizes_[i] = target;
            return true;
        }
    }
    return applySize(face, target);
}

void TextEngine::setPixelSize(int px) {
    pixelSize_ = std::max(px, 1);
    if (face_ == nullptr) return;
    if (!applySize(face_, pixelSize_)) {
        unload();
        return;
    }
    activePixelSize_ = pixelSize_;
    activeSizes_[0] = pixelSize_;
    for (std::size_t i = 1; i < kWeightCount; ++i) {
        if (weightFaces_[i] != nullptr) {
            applySize(weightFaces_[i], pixelSize_);
            activeSizes_[i] = pixelSize_;
        }
    }
}

void TextEngine::setDpi(int dpi) {
    dpi_ = std::max(dpi, 1);
    if (face_ == nullptr) return;
    activePixelSize_ = 0;
    activeSizes_.fill(0);
    if (!applySize(face_, pixelSize_)) {
        unload();
        return;
    }
    activePixelSize_ = pixelSize_;
    activeSizes_[0] = pixelSize_;
    resetCache();
}

void TextEngine::resetCache() {
    atlas_.clear();
    sizeCache_.clear();
    activePixelSize_ = 0;
    activeSizes_.fill(0);
    if (face_ != nullptr) {
        if (applySize(face_, pixelSize_)) {
            activePixelSize_ = pixelSize_;
            activeSizes_[0] = pixelSize_;
            prewarm(kPrewarmCharacters);
        }
    }
}

void TextEngine::prewarm(std::string_view text) {
    for (char32_t codepoint : decodeUtf8(text)) lookupGlyph(codepoint, 0, FontWeight::Regular);
}

void TextEngine::prewarmWeightSize(std::string_view text, int px, FontWeight weight) {
    for (char32_t codepoint : decodeUtf8(text)) lookupGlyph(codepoint, px, weight);
}

TextEngine::GlyphLookup TextEngine::lookupGlyph(char32_t codepoint, int px,
                                                FontWeight weight) const {
    GlyphLookup lookup;
    FT_FaceRec_* face = faceFor(weight);
    if (face == nullptr) return lookup;
    const int size = resolveSize(px);
    std::size_t faceIdx = 0;
    for (std::size_t i = 0; i < kWeightCount; ++i) {
        if (weightFaces_[i] == face) { faceIdx = i; break; }
    }
    const FT_UInt index = (codepoint >= 0x20 && codepoint < 128)
                              ? asciiGlyphIndex_[faceIdx][codepoint]
                              : FT_Get_Char_Index(face, codepoint);
    lookup.missing = index == 0;
    const GlyphKey key{face, size, index};
    if (const GlyphCell* cached = atlas_.find(key)) {
        lookup.cell = cached;
        return lookup;
    }
    if (!ensureSize(weight, size)) {
        lookup.error = error_.empty() ? "cannot set font size" : error_;
        return lookup;
    }
    if (FT_Load_Char(face, codepoint, kLoadFlags) != 0) {
        lookup.error = "FT_Load_Char failed for U+" + std::to_string((unsigned)codepoint);
        return lookup;
    }
    // Only synthesize heavy stroke when no real Bold/ExtraBold companion face
    // is loaded (e.g. legacy single-weight DejaVuSans.ttf fallback).
    if (!hasFamily_ && size >= 56 && face->glyph->format == FT_GLYPH_FORMAT_OUTLINE)
        FT_Outline_Embolden(&face->glyph->outline, size * 2);
    if (FT_Render_Glyph(face->glyph, FT_RENDER_MODE_NORMAL) != 0) {
        lookup.error = "FT_Render_Glyph failed for U+" + std::to_string((unsigned)codepoint);
        return lookup;
    }
    ++rasterizations_;
    const FT_GlyphSlot slot = face->glyph;
    const FT_Bitmap& bitmap = slot->bitmap;
    if (bitmap.pixel_mode != FT_PIXEL_MODE_GRAY) {
        lookup.error = "unsupported glyph pixel mode " + std::to_string(bitmap.pixel_mode);
        return lookup;
    }
    lookup.cell = atlas_.insert(key, (int)bitmap.width, (int)bitmap.rows, slot->bitmap_left,
                                slot->bitmap_top, wholePixels(slot->advance.x), bitmap.buffer,
                                (int)bitmap.pitch);
    if (lookup.cell == nullptr)
        lookup.error = "glyph U+" + std::to_string((unsigned)codepoint) +
                       " is larger than an atlas cell";
    return lookup;
}

const GlyphCell* TextEngine::glyph(char32_t codepoint, int px, FontWeight weight) const {
    return lookupGlyph(codepoint, px, weight).cell;
}

int TextEngine::glyphAdvance(char32_t codepoint, int px, FontWeight weight) const {
    FT_FaceRec_* face = faceFor(weight);
    if (face == nullptr) return 0;
    const int size = resolveSize(px);
    std::size_t faceIdx = 0;
    for (std::size_t i = 0; i < kWeightCount; ++i) {
        if (weightFaces_[i] == face) { faceIdx = i; break; }
    }
    const std::uint64_t cacheKey = (std::uint64_t(faceIdx) << 32) | std::uint32_t(size);
    if (codepoint >= 0x20 && codepoint < 128) {
        auto& entry = sizeCache_[cacheKey];
        const std::int16_t cachedAdv = entry.asciiAdvance[codepoint];
        if (cachedAdv >= 0) return cachedAdv;
        const FT_UInt index = asciiGlyphIndex_[faceIdx][codepoint];
        if (const GlyphCell* cached = atlas_.find(GlyphKey{face, size, index})) {
            entry.asciiAdvance[codepoint] = static_cast<std::int16_t>(cached->advance);
            return cached->advance;
        }
        if (!ensureSize(weight, size)) return 0;
        if (FT_Load_Char(face, codepoint, kLoadFlags) != 0) return 0;
        const int adv = wholePixels(face->glyph->advance.x);
        entry.asciiAdvance[codepoint] = static_cast<std::int16_t>(std::max(0, adv));
        return adv;
    }
    const FT_UInt index = FT_Get_Char_Index(face, codepoint);
    if (const GlyphCell* cached = atlas_.find(GlyphKey{face, size, index}))
        return cached->advance;
    if (!ensureSize(weight, size)) return 0;
    if (FT_Load_Char(face, codepoint, kLoadFlags) != 0) return 0;
    return wholePixels(face->glyph->advance.x);
}

int TextEngine::kerning(char32_t prev, char32_t curr, int px, FontWeight weight) const {
    if (prev == 0 || curr == 0) return 0;
    FT_FaceRec_* face = faceFor(weight);
    if (face == nullptr) return 0;
    std::size_t faceIdx = 0;
    for (std::size_t i = 0; i < kWeightCount; ++i) {
        if (weightFaces_[i] == face) { faceIdx = i; break; }
    }
    if (!hasKerning_[faceIdx]) return 0;
    const int size = resolveSize(px);
    if (!ensureSize(weight, size)) return 0;
    const FT_UInt left = (prev >= 0x20 && prev < 128) ? asciiGlyphIndex_[faceIdx][prev]
                                                      : FT_Get_Char_Index(face, prev);
    const FT_UInt right = (curr >= 0x20 && curr < 128) ? asciiGlyphIndex_[faceIdx][curr]
                                                       : FT_Get_Char_Index(face, curr);
    if (left == 0 || right == 0) return 0;
    FT_Vector delta{0, 0};
    if (FT_Get_Kerning(face, left, right, FT_KERNING_DEFAULT, &delta) != 0) return 0;
    return wholePixels(delta.x);
}

TextMetrics TextEngine::metrics(int px, FontWeight weight) const {
    FT_FaceRec_* face = faceFor(weight);
    if (face == nullptr || face->size == nullptr) return {};
    const int size = resolveSize(px);
    std::size_t faceIdx = 0;
    for (std::size_t i = 0; i < kWeightCount; ++i) {
        if (weightFaces_[i] == face) { faceIdx = i; break; }
    }
    const std::uint64_t cacheKey = (std::uint64_t(faceIdx) << 32) | std::uint32_t(size);
    auto& entry = sizeCache_[cacheKey];
    if (entry.metrics.lineHeight > 0) return entry.metrics;
    if (!ensureSize(weight, size)) return {};
    const FT_Size_Metrics& sm = face->size->metrics;
    TextMetrics m;
    m.ascent = roundUpPixels(sm.ascender);
    m.descent = roundUpPixels(-sm.descender);
    m.lineHeight = std::max(roundUpPixels(sm.height), m.ascent + m.descent);
    entry.metrics = m;
    return m;
}

TextMetrics TextEngine::measureUtf8(std::string_view text, int px, FontWeight weight) const {
    if (faceFor(weight) == nullptr) return {};
    const int size = resolveSize(px);
    if (!ensureSize(weight, size)) return {};
    std::vector<std::string> lines = splitLines(text);
    TextMetrics m = metrics(size, weight);
    for (const std::string& line : lines) {
        int width = 0;
        char32_t prev = 0;
        for (char32_t cp : decodeUtf8(line)) {
            width += kerning(prev, cp, size, weight);
            width += glyphAdvance(cp, size, weight);
            prev = cp;
        }
        m.width = std::max(m.width, width);
    }
    m.height = (int)lines.size() * m.lineHeight;
    return m;
}

RenderedText TextEngine::renderUtf8(std::string_view text, int maxWidth, RenderFlags flags,
                                    int px, FontWeight weight) const {
    RenderedText out;
    if (faceFor(weight) == nullptr) {
        out.error = error_.empty() ? "no font loaded" : error_;
        return out;
    }
    const int size = resolveSize(px);
    if (!ensureSize(weight, size)) {
        out.error = error_.empty() ? "cannot set font size" : error_;
        return out;
    }
    std::vector<std::string> lines =
        (flags.wrap && maxWidth > 0) ? wrapText(*this, text, maxWidth, size) : splitLines(text);
    if (flags.ellipsis && maxWidth > 0)
        for (std::string& line : lines) line = ellipsizeText(*this, line, maxWidth, size);

    const TextMetrics m = metrics(size, weight);
    std::vector<int> widths;
    widths.reserve(lines.size());
    for (const std::string& line : lines) {
        int width = 0;
        char32_t prev = 0;
        for (char32_t cp : decodeUtf8(line)) {
            width += kerning(prev, cp, size, weight);
            width += glyphAdvance(cp, size, weight);
            prev = cp;
        }
        widths.push_back(width);
    }
    int width = 0;
    for (int lineWidth : widths) width = std::max(width, lineWidth);

    out.coverage.width = width;
    out.coverage.height = (int)lines.size() * m.lineHeight;
    out.coverage.stride = width;
    out.coverage.pixels.assign((std::size_t)std::max(width, 0) *
                                   (std::size_t)std::max(out.coverage.height, 0),
                              0);
    out.lineAdvances = widths;
    out.ok = true;

    for (std::size_t line = 0; line < lines.size(); ++line) {
        const int baseline = (int)line * m.lineHeight + m.ascent;
        int penX = 0;
        char32_t prev = 0;
        for (char32_t cp : decodeUtf8(lines[line])) {
            const GlyphLookup lookup = lookupGlyph(cp, size, weight);
            if (lookup.cell == nullptr) {
                out.ok = false;
                out.error = lookup.error;
                return out;
            }
            if (lookup.missing) ++out.missingGlyphs;
            penX += kerning(prev, cp, size, weight);
            blitGlyph(out.coverage, atlas_.sheet(), *lookup.cell, penX + lookup.cell->bearingX,
                      baseline - lookup.cell->bearingY);
            penX += lookup.cell->advance;
            prev = cp;
        }
    }
    return out;
}

} // namespace ui
