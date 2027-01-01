#include "ui/text_layout.hpp"

#include <algorithm>

#include "ui/bitmap_font.hpp"
#include "ui/layout.hpp"

namespace ui {
namespace {

constexpr char32_t kEllipsis = (char32_t)kEllipsisCodepoint;
constexpr char32_t kReplacement = (char32_t)kReplacementCodepoint;

void appendUtf8(std::string& out, char32_t cp) {
    if (cp < 0x80) {
        out += (char)cp;
    } else if (cp < 0x800) {
        out += (char)(0xC0 | (cp >> 6));
        out += (char)(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out += (char)(0xE0 | (cp >> 12));
        out += (char)(0x80 | ((cp >> 6) & 0x3F));
        out += (char)(0x80 | (cp & 0x3F));
    } else {
        out += (char)(0xF0 | (cp >> 18));
        out += (char)(0x80 | ((cp >> 12) & 0x3F));
        out += (char)(0x80 | ((cp >> 6) & 0x3F));
        out += (char)(0x80 | (cp & 0x3F));
    }
}

// The greedy rules below are shared by the bitmap font and a real face; the
// only difference is the per-code-point advance, so it is a parameter.
//
// `advance` returns whole pixels for one code point.
template <typename Advance>
int widthOf(std::string_view text, Advance advance) {
    int width = 0;
    for (char32_t cp : decodeUtf8(text)) width += advance(cp);
    return width;
}

// maxWidth <= 0 means "do not wrap": the text comes back as one line and
// clipping stays the painter's decision.
template <typename Advance>
std::vector<std::string> wrapByAdvance(std::string_view text, int maxWidth, Advance advance) {
    std::vector<std::string> lines;
    if (maxWidth <= 0) {
        if (!text.empty()) lines.emplace_back(text);
        return lines;
    }
    std::string line;
    std::string word;
    int lineWidth = 0, wordWidth = 0;
    const auto breakLine = [&] {
        lines.push_back(line);
        line.clear();
        lineWidth = 0;
    };
    const auto flushWord = [&] {
        if (word.empty()) return;
        const int spaceWidth = lineWidth > 0 ? advance(U' ') : 0;
        if (lineWidth > 0) {
            if (lineWidth + spaceWidth + wordWidth <= maxWidth) {
                line += ' ';
                lineWidth += spaceWidth;
            } else {
                breakLine();
            }
        }
        // A single word wider than the line still has to fit: break it
        // between code points (never inside one).
        for (char32_t cp : decodeUtf8(word)) {
            const int cpWidth = advance(cp);
            if (lineWidth > 0 && lineWidth + cpWidth > maxWidth) breakLine();
            appendUtf8(line, cp);
            lineWidth += cpWidth;
        }
        word.clear();
        wordWidth = 0;
    };
    for (char32_t cp : decodeUtf8(text)) {
        if (cp == U'\n') {
            flushWord();
            breakLine();
        } else if (cp == U' ') {
            flushWord();
        } else {
            appendUtf8(word, cp);
            wordWidth += advance(cp);
        }
    }
    flushWord();
    if (!line.empty()) lines.push_back(line);
    return lines;
}

// The longest prefix that fits together with U+2026, or "" when not even the
// ellipsis fits.
template <typename Advance>
std::string ellipsizeByAdvance(std::string_view text, int maxWidth, Advance advance) {
    if (widthOf(text, advance) <= maxWidth) return std::string(text);
    const int ellipsisWidth = advance(kEllipsis);
    if (ellipsisWidth > maxWidth) return {};
    std::string out;
    int width = 0;
    for (char32_t cp : decodeUtf8(text)) {
        const int cpWidth = advance(cp);
        if (width + cpWidth + ellipsisWidth > maxWidth) break;
        appendUtf8(out, cp);
        width += cpWidth;
    }
    appendUtf8(out, kEllipsis);
    return out;
}

} // namespace

int textAdvance(int scale) { return (kBitmapGlyphW + 1) * std::max(scale, 1); }

int textLineHeight(int scale) { return (kBitmapGlyphH + 2) * std::max(scale, 1); }

char32_t nextUtf8(std::string_view text, std::size_t& i) {
    if (i >= text.size()) return 0;
    const auto lead = static_cast<unsigned char>(text[i]);
    if (lead < 0x80) {
        ++i;
        return lead;
    }
    int len = 0;
    char32_t cp = 0;
    if ((lead & 0xE0) == 0xC0) {
        len = 2;
        cp = lead & 0x1Fu;
    } else if ((lead & 0xF0) == 0xE0) {
        len = 3;
        cp = lead & 0x0Fu;
    } else if ((lead & 0xF8) == 0xF0) {
        len = 4;
        cp = lead & 0x07u;
    }
    bool valid = len != 0 && i + (std::size_t)len <= text.size();
    for (int k = 1; valid && k < len; ++k) {
        const auto cont = static_cast<unsigned char>(text[i + (std::size_t)k]);
        if ((cont & 0xC0) != 0x80) {
            valid = false;
            break;
        }
        cp = (cp << 6) | (cont & 0x3Fu);
    }
    if (valid && ((len == 2 && cp < 0x80) || (len == 3 && cp < 0x800) ||
                  (len == 4 && (cp < 0x10000 || cp > 0x10FFFF)) ||
                  (cp >= 0xD800 && cp <= 0xDFFF)))
        valid = false;
    if (valid) {
        i += (std::size_t)len;
        return cp;
    }
    ++i;
    return kReplacement;
}

std::vector<char32_t> decodeUtf8(std::string_view text) {
    std::vector<char32_t> out;
    out.reserve(text.size());
    std::size_t i = 0;
    while (i < text.size()) out.push_back(nextUtf8(text, i));
    return out;
}

int measureTextWidth(std::string_view text, int scale) {
    return (int)decodeUtf8(text).size() * textAdvance(scale);
}

std::vector<std::string> wrapText(std::string_view text, int maxWidth, int scale) {
    // The bitmap font is monospaced, so a width narrower than one cell keeps
    // the text unwrapped rather than splitting it.
    const int cells = maxWidth / textAdvance(scale);
    return wrapByAdvance(text, cells <= 0 ? 0 : cells * textAdvance(scale),
                         [scale](char32_t) { return textAdvance(scale); });
}

std::string ellipsizeText(std::string_view text, int maxWidth, int scale) {
    // Same monospace cell rule: fewer than one cell means nothing fits.
    const int cells = maxWidth / textAdvance(scale);
    return ellipsizeByAdvance(text, cells * textAdvance(scale),
                              [scale](char32_t) { return textAdvance(scale); });
}

std::vector<Rect> textRunRects(std::string_view text, int x, int y, int scale, Rect clip) {
    const int unit = std::max(scale, 1);
    const int advance = textAdvance(scale);
    std::vector<Rect> rects;
    int penX = x, penY = y;
    for (char32_t cp : decodeUtf8(text)) {
        if (cp == U'\n') {
            penX = x;
            penY += textLineHeight(scale);
            continue;
        }
        const std::uint8_t* rows = bitmapGlyph(cp);
        for (int row = 0; row < kBitmapGlyphH; ++row) {
            int col = 0;
            while (col < kBitmapGlyphW) {
                const auto bit = [&](int c) { return rows[row] & (1u << (kBitmapGlyphW - 1 - c)); };
                if (!bit(col)) {
                    ++col;
                    continue;
                }
                int run = 0;
                while (col + run < kBitmapGlyphW && bit(col + run)) ++run;
                const Rect r = intersect(
                    Rect{penX + col * unit, penY + row * unit, run * unit, unit}, clip);
                if (r.w > 0 && r.h > 0) rects.push_back(r);
                col += run;
            }
        }
        penX += advance;
    }
    return rects;
}

int measureTextWidth(const TextEngine& engine, std::string_view text, int px, FontWeight weight) {
    int widest = 0;
    std::size_t start = 0;
    for (;;) {
        const std::size_t end = text.find('\n', start);
        int width = 0;
        std::size_t at = start;
        const std::size_t stop = (end == std::string_view::npos) ? text.size() : end;
        while (at < stop) width += engine.glyphAdvance(nextUtf8(text, at), px, weight);
        widest = std::max(widest, width);
        if (end == std::string_view::npos) return widest;
        start = end + 1;
    }
}

std::vector<std::string> wrapText(const TextEngine& engine, std::string_view text, int maxWidth,
                                  int px, FontWeight weight) {
    return wrapByAdvance(text, maxWidth, [&engine, px, weight](char32_t cp) {
        return engine.glyphAdvance(cp, px, weight);
    });
}

std::string ellipsizeText(const TextEngine& engine, std::string_view text, int maxWidth, int px,
                          FontWeight weight) {
    return ellipsizeByAdvance(text, maxWidth, [&engine, px, weight](char32_t cp) {
        return engine.glyphAdvance(cp, px, weight);
    });
}

} // namespace ui
