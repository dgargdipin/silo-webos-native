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

} // namespace

int textAdvance(int scale) { return (kBitmapGlyphW + 1) * std::max(scale, 1); }

int textLineHeight(int scale) { return (kBitmapGlyphH + 2) * std::max(scale, 1); }

std::vector<char32_t> decodeUtf8(std::string_view text) {
    std::vector<char32_t> out;
    out.reserve(text.size());
    std::size_t i = 0;
    while (i < text.size()) {
        const auto lead = (unsigned char)text[i];
        if (lead < 0x80) {
            out.push_back(lead);
            ++i;
            continue;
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
            const auto cont = (unsigned char)text[i + (std::size_t)k];
            if ((cont & 0xC0) != 0x80) {
                valid = false;
                break;
            }
            cp = (cp << 6) | (cont & 0x3Fu);
        }
        // Overlong forms, UTF-16 surrogates and out-of-range values are not
        // valid code points; each such sequence is one U+FFFD.
        if (valid && ((len == 2 && cp < 0x80) || (len == 3 && cp < 0x800) ||
                      (len == 4 && (cp < 0x10000 || cp > 0x10FFFF)) ||
                      (cp >= 0xD800 && cp <= 0xDFFF)))
            valid = false;
        if (valid) {
            out.push_back(cp);
            i += (std::size_t)len;
        } else {
            out.push_back(kReplacement);
            ++i;
        }
    }
    return out;
}

int measureTextWidth(std::string_view text, int scale) {
    return (int)decodeUtf8(text).size() * textAdvance(scale);
}

std::vector<std::string> wrapText(std::string_view text, int maxWidth, int scale) {
    std::vector<std::string> lines;
    const int cells = maxWidth / textAdvance(scale);
    if (cells <= 0) {
        if (!text.empty()) lines.emplace_back(text);
        return lines;
    }
    std::string line;
    std::string word;
    int lineCells = 0, wordCells = 0;
    const auto breakLine = [&] {
        lines.push_back(line);
        line.clear();
        lineCells = 0;
    };
    const auto flushWord = [&] {
        if (wordCells == 0) return;
        if (lineCells > 0) {
            if (lineCells + 1 + wordCells <= cells) {
                line += ' ';
                ++lineCells;
            } else {
                breakLine();
            }
        }
        // A single word wider than the line still has to fit: break it
        // between code points (never inside one).
        for (char32_t cp : decodeUtf8(word)) {
            if (lineCells == cells) breakLine();
            appendUtf8(line, cp);
            ++lineCells;
        }
        word.clear();
        wordCells = 0;
    };
    for (char32_t cp : decodeUtf8(text)) {
        if (cp == U'\n') {
            flushWord();
            breakLine();
        } else if (cp == U' ') {
            flushWord();
        } else {
            appendUtf8(word, cp);
            ++wordCells;
        }
    }
    flushWord();
    if (!line.empty()) lines.push_back(line);
    return lines;
}

std::string ellipsizeText(std::string_view text, int maxWidth, int scale) {
    const auto cps = decodeUtf8(text);
    const int cells = maxWidth / textAdvance(scale);
    if ((int)cps.size() <= cells) return std::string(text);
    if (cells <= 0) return {};
    std::string out;
    for (int i = 0; i < cells - 1; ++i) appendUtf8(out, cps[(std::size_t)i]);
    appendUtf8(out, kEllipsis);
    return out;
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

} // namespace ui
