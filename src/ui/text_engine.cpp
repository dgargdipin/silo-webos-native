#include "ui/text_engine.hpp"

#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_OUTLINE_H

#include <algorithm>
#include <filesystem>

#include "ui/text_layout.hpp"

namespace ui {
namespace {

// Pinned load flags: native hinting aimed at normal rendering, no auto-hinter
// (it changes between FreeType releases), no embedded bitmaps. With integer
// pen positions this is what makes coverage reproducible.
constexpr int kLoadFlags = FT_LOAD_TARGET_NORMAL | FT_LOAD_NO_AUTOHINT | FT_LOAD_NO_BITMAP;

int wholePixels(FT_Pos value) { return (int)((value + 32) >> 6); }          // round 26.6
int roundUpPixels(FT_Pos value) { return (int)((value + 63) >> 6); }        // ceil 26.6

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

// Copies one cached glyph into the run at an integer pen position. Overlapping
// outlines take the maximum, not a sum, so coverage never brightens past full
// ink.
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
    if (face_ != nullptr) FT_Done_Face(face_);
    face_ = nullptr;
    if (library_ != nullptr) FT_Done_FreeType(library_);
    library_ = nullptr;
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

bool TextEngine::loadFace(const std::string& path) {
    FT_Face face = nullptr;
    const FT_Error rc = FT_New_Face(library_, path.c_str(), 0, &face);
    if (rc != 0) {
        fail("FT_New_Face failed (" + std::to_string(rc) + "): " + path);
        return false;
    }
    face_ = face;
    // Code points, not byte encodings: without a Unicode charmap every
    // lookup would silently return .notdef.
    if (FT_Select_Charmap(face_, FT_ENCODING_UNICODE) != 0) {
        fail("font has no Unicode charmap: " + path);
        unload();
        return false;
    }
    fontPath_ = path;
    activePixelSize_ = 0;
    if (!applySize(pixelSize_)) {
        unload();
        return false;
    }
    resetCache();
    error_.clear();
    return true;
}

bool TextEngine::applySize(int px) const {
    if (face_ == nullptr) return false;
    const int target = std::max(px, 1);
    if (activePixelSize_ == target) return true;
    if (FT_Set_Char_Size(face_, 0, (FT_F26Dot6)target * 64, (FT_UInt)dpi_,
                         (FT_UInt)dpi_) != 0) {
        const_cast<TextEngine*>(this)->fail("FT_Set_Char_Size failed at " +
                                            std::to_string(target) + "px/" +
                                            std::to_string(dpi_) + "dpi");
        return false;
    }
    activePixelSize_ = target;
    return true;
}

bool TextEngine::ensureSize(int px) const { return applySize(resolveSize(px)); }

void TextEngine::setPixelSize(int px) {
    pixelSize_ = std::max(px, 1);
    if (face_ == nullptr) return;
    if (!applySize(pixelSize_)) {
        unload();
    }
}

void TextEngine::setDpi(int dpi) {
    dpi_ = std::max(dpi, 1);
    if (face_ == nullptr) return;
    activePixelSize_ = 0;
    if (!applySize(pixelSize_)) {
        unload();
        return;
    }
    // DPI is part of the rasterization, not the key; a rare change still drops
    // only the cells rasterized under the old DPI.
    resetCache();
}

void TextEngine::resetCache() {
    // Cells rasterized from another face (or DPI) are unusable: drop them and
    // put the common UI alphabet back in at the current size.
    atlas_.clear();
    activePixelSize_ = 0;
    if (face_ != nullptr) {
        applySize(pixelSize_);
        prewarm(kPrewarmCharacters);
    }
}

void TextEngine::prewarm(std::string_view text) {
    for (char32_t codepoint : decodeUtf8(text)) lookupGlyph(codepoint, 0);
}

TextEngine::GlyphLookup TextEngine::lookupGlyph(char32_t codepoint, int px) const {
    GlyphLookup lookup;
    if (face_ == nullptr) return lookup;
    const int size = resolveSize(px);
    if (!ensureSize(size)) {
        lookup.error = error_.empty() ? "cannot set font size" : error_;
        return lookup;
    }
    const FT_UInt index = FT_Get_Char_Index(face_, codepoint);
    lookup.missing = index == 0;
    const GlyphKey key{face_, size, index};
    if (const GlyphCell* cached = atlas_.find(key)) {
        lookup.cell = cached;
        return lookup;
    }
    if (FT_Load_Char(face_, codepoint, kLoadFlags) != 0) {
        lookup.error = "FT_Load_Char failed for U+" + std::to_string((unsigned)codepoint);
        return lookup;
    }
    // Give display titles a heavier stroke without changing measured advances.
    if (size >= 56 && face_->glyph->format == FT_GLYPH_FORMAT_OUTLINE)
        FT_Outline_Embolden(&face_->glyph->outline, size * 2);
    if (FT_Render_Glyph(face_->glyph, FT_RENDER_MODE_NORMAL) != 0) {
        lookup.error = "FT_Render_Glyph failed for U+" + std::to_string((unsigned)codepoint);
        return lookup;
    }
    ++rasterizations_;
    const FT_GlyphSlot slot = face_->glyph;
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

const GlyphCell* TextEngine::glyph(char32_t codepoint, int px) const {
    return lookupGlyph(codepoint, px).cell;
}

int TextEngine::glyphAdvance(char32_t codepoint, int px) const {
    if (face_ == nullptr) return 0;
    const int size = resolveSize(px);
    if (!ensureSize(size)) return 0;
    const FT_UInt index = FT_Get_Char_Index(face_, codepoint);
    if (const GlyphCell* cached = atlas_.find(GlyphKey{face_, size, index}))
        return cached->advance;
    if (FT_Load_Char(face_, codepoint, kLoadFlags) != 0) return 0;
    return wholePixels(face_->glyph->advance.x);
}

TextMetrics TextEngine::metrics(int px) const {
    TextMetrics m;
    if (face_ == nullptr || face_->size == nullptr) return m;
    if (!ensureSize(px)) return m;
    const FT_Size_Metrics& size = face_->size->metrics;
    m.ascent = roundUpPixels(size.ascender);
    m.descent = roundUpPixels(-size.descender);
    m.lineHeight = std::max(roundUpPixels(size.height), m.ascent + m.descent);
    return m;
}

TextMetrics TextEngine::measureUtf8(std::string_view text, int px) const {
    if (face_ == nullptr) return {};
    const int size = resolveSize(px);
    if (!ensureSize(size)) return {};
    std::vector<std::string> lines = splitLines(text);
    TextMetrics m = metrics(size);
    for (const std::string& line : lines) {
        int width = 0;
        for (char32_t cp : decodeUtf8(line)) width += glyphAdvance(cp, size);
        m.width = std::max(m.width, width);
    }
    m.height = (int)lines.size() * m.lineHeight;
    return m;
}

RenderedText TextEngine::renderUtf8(std::string_view text, int maxWidth, RenderFlags flags,
                                    int px) const {
    RenderedText out;
    if (face_ == nullptr) {
        out.error = error_.empty() ? "no font loaded" : error_;
        return out;
    }
    const int size = resolveSize(px);
    if (!ensureSize(size)) {
        out.error = error_.empty() ? "cannot set font size" : error_;
        return out;
    }
    std::vector<std::string> lines =
        (flags.wrap && maxWidth > 0) ? wrapText(*this, text, maxWidth, size) : splitLines(text);
    if (flags.ellipsis && maxWidth > 0)
        for (std::string& line : lines) line = ellipsizeText(*this, line, maxWidth, size);

    const TextMetrics m = metrics(size);
    std::vector<int> widths;
    widths.reserve(lines.size());
    for (const std::string& line : lines) {
        int width = 0;
        for (char32_t cp : decodeUtf8(line)) width += glyphAdvance(cp, size);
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
        for (char32_t cp : decodeUtf8(lines[line])) {
            const GlyphLookup lookup = lookupGlyph(cp, size);
            if (lookup.cell == nullptr) {
                out.ok = false;
                out.error = lookup.error;
                return out;
            }
            if (lookup.missing) ++out.missingGlyphs;
            blitGlyph(out.coverage, atlas_.sheet(), *lookup.cell, penX + lookup.cell->bearingX,
                      baseline - lookup.cell->bearingY);
            penX += lookup.cell->advance;
        }
    }
    return out;
}

} // namespace ui
