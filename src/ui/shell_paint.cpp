#include "ui/shell_paint.hpp"

#include <algorithm>
#include <cmath>
#include <unordered_map>

#include "ui/layout.hpp"

namespace ui {
namespace {

// The software reference rasterizer paints opaque rects only: a pixel at or
// above half coverage paints, the rest stays clear.
constexpr std::uint8_t kOpaqueCoverage = 128;

// Text sits at this inset inside its element box (unchanged since M2, so the
// bitmap-font goldens stay byte-identical).
constexpr int kTextInset = 4;

// Text state for one walk: the bitmap font when `engine` is null, the real
// face otherwise, plus the failures that must not become a blank frame.
struct TextPainter {
    const TextEngine* engine = nullptr;
    std::vector<TextLayer> layers;
    bool ok = true;
    std::string error;
    int missingGlyphs = 0;
};

// One element's posed box: focus scale about the center, lifted upward, plus
// the shadow it casts. Logical rects are never modified and clipping is left
// to the caller, which knows the clip it paints into.
struct PosedBox {
    Rect box;
    float fx = 0.0f;
    float fy = 0.0f;
    float fw = 0.0f;
    float fh = 0.0f;
    bool hasSubpixel = false;
    Rect shadow;
    bool hasShadow = false;
    bool focused = false;
    float focusAmount = 0.0f;
    float poseOffsetX = 0.0f;
    float poseOffsetY = 0.0f;
};

PosedBox poseOf(const Element& e, std::string_view focusedId, const PoseSource& poseFor,
                float inheritedOffsetX = 0.0f, float inheritedOffsetY = 0.0f) {
    FocusPose pose = poseFor(e.id);
    // Wide choices stay inside the safe area, including utility screens.
    if (e.style.decoration != Decoration::Cover && e.rect.w >= 350) {
        pose.scale = std::min(pose.scale, 1.01f);
        pose.liftPx = 0;
    }
    const float cx = float(e.rect.x) + float(e.rect.w) * 0.5f;
    const float cy = float(e.rect.y) + float(e.rect.h) * 0.5f;
    const float fw = float(e.rect.w) * pose.scale;
    const float fh = float(e.rect.h) * pose.scale;
    const float fx = cx - fw * 0.5f + inheritedOffsetX + pose.offsetX;
    const float fy = cy - fh * 0.5f - pose.liftPx + inheritedOffsetY + pose.offsetY;
    Rect r;
    r.w = (int)std::lround(fw);
    r.h = (int)std::lround(fh);
    r.x = (int)std::lround(fx);
    r.y = (int)std::lround(fy);
    const int shadow = (int)std::lround(pose.shadowOffsetPx);
    PosedBox box;
    box.box = r;
    box.fx = fx;
    box.fy = fy;
    box.fw = fw;
    box.fh = fh;
    box.hasSubpixel = (pose.scale != 1.0f || pose.liftPx != 0.0f ||
                       inheritedOffsetX != 0.0f || inheritedOffsetY != 0.0f ||
                       pose.offsetX != 0.0f || pose.offsetY != 0.0f);
    box.shadow = Rect{r.x, r.y + shadow, r.w, r.h};
    box.hasShadow = shadow > 0;
    box.focused = e.id == focusedId;
    box.poseOffsetX = pose.offsetX;
    box.poseOffsetY = pose.offsetY;
    if (theme::reducedMotion()) {
        box.focusAmount = box.focused ? 1.0f : 0.0f;
    } else {
        box.focusAmount = std::clamp((pose.scale - 1.0f) / 0.05f, 0.0f, 1.0f);
        if (box.focused && box.focusAmount < 0.01f) box.focusAmount = 1.0f;
    }
    return box;
}

FontWeight resolvedTextWeight(const Element& e) {
    const TextStyle& ts = e.style.text;
    return ts.weightExplicit ? ts.weight : theme::roleDefaultWeight(ts.role);
}

int resolvedTextPx(const Element& e) {
    const TextStyle& ts = e.style.text;
    int base = ts.basePx;
    if (base <= 0) {
        // Legacy builders that only set style.height keep their old em size;
        // buttons and containers use the role default instead of their box.
        if (e.type == ElementType::Label && e.style.height.px && *e.style.height.px > 0 &&
            *e.style.height.px <= 120)
            base = *e.style.height.px;
        else
            base = theme::roleDefaultSize(ts.role);
    }
    return std::max(1, theme::typeScale(base));
}

std::vector<std::string> splitTextLines(std::string_view text) {
    std::vector<std::string> lines;
    if (text.empty()) return lines;
    std::size_t start = 0;
    for (;;) {
        const std::size_t end = text.find('\n', start);
        lines.emplace_back(text.substr(start, end == std::string_view::npos ? std::string_view::npos
                                                                            : end - start));
        if (end == std::string_view::npos) return lines;
        start = end + 1;
    }
}

std::vector<std::string> layoutTextLines(const TextEngine& engine, std::string_view content,
                                         int px, int maxWidth, bool wrap, bool ellipsis,
                                         int maxLines, FontWeight weight = FontWeight::Regular) {
    if (content.empty()) return {};
    std::vector<std::string> lines =
        (wrap && maxWidth > 0) ? wrapText(engine, content, maxWidth, px, weight)
                               : splitTextLines(content);
    bool truncated = false;
    if (maxLines > 0 && (int)lines.size() > maxLines) {
        lines.resize((std::size_t)maxLines);
        truncated = true;
    }
    if (ellipsis && maxWidth > 0) {
        for (std::size_t i = 0; i < lines.size(); ++i) {
            const bool needForce = truncated && i + 1 == lines.size();
            if (!needForce) {
                lines[i] = ellipsizeText(engine, lines[i], maxWidth, px, weight);
                continue;
            }
            std::string trimmed = lines[i];
            auto stripTrailingPunct = [](std::string& s) {
                while (!s.empty() && (s.back() == ' ' || s.back() == ',' || s.back() == ';' ||
                                      s.back() == ':' || s.back() == '-')) {
                    s.pop_back();
                }
            };
            stripTrailingPunct(trimmed);
            while (!trimmed.empty() &&
                   measureTextWidth(engine, trimmed + "\xE2\x80\xA6", px, weight) > maxWidth) {
                const std::size_t sp = trimmed.rfind(' ');
                if (sp != std::string::npos && sp > 0) {
                    trimmed.resize(sp);
                } else {
                    trimmed.pop_back();
                    while (!trimmed.empty() && (static_cast<unsigned char>(trimmed.back()) & 0xC0) == 0x80)
                        trimmed.pop_back();
                }
                stripTrailingPunct(trimmed);
            }
            if (!trimmed.empty()) {
                lines[i] = trimmed + "\xE2\x80\xA6";
            } else if (measureTextWidth(engine, "\xE2\x80\xA6", px) <= maxWidth) {
                lines[i] = "\xE2\x80\xA6";
            } else {
                lines[i].clear();
            }
        }
    }
    return lines;
}

int textOriginY(int boxY, int boxH, int lineHeight, int lineCount) {
    const int total = lineHeight * lineCount;
    if (total >= boxH) return boxY + boxH - total;
    return boxY + (boxH - total) / 2;
}

Rgb resolvedTextColor(const Element& e, Rgb inherited, Rgb background) {
    Rgb preferred = e.style.text.color.value_or(inherited);
    return theme::readableOn(background, preferred);
}

Rgb elementFill(const Element& e, bool focused) {
    if (e.style.background) return *e.style.background;
    return focused ? theme::buttonFocused() : theme::button();
}

void appendEngineText(TextPainter& text, std::vector<PaintRect>& paint, const Element& e,
                      Rect box, Rect ancestorClip, Rgb color) {
    if (e.text.empty() || e.style.text.hidden) return;
    const Rect ownBox = intersect(box, ancestorClip);
    if (ownBox.w <= 0 || ownBox.h <= 0) return;
    const int x = box.x + kTextInset;
    const int maxWidth = std::max(0, box.w - 2 * kTextInset);
    const int px = resolvedTextPx(e);
    const TextStyle& ts = e.style.text;
    const std::vector<std::string> lines =
        layoutTextLines(*text.engine, e.text, px, maxWidth, ts.wrap, ts.ellipsis, ts.maxLines);
    if (lines.empty()) return;
    std::string joined;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (i) joined += '\n';
        joined += lines[i];
    }
    const RenderedText rendered =
        text.engine->renderUtf8(joined, 0, RenderFlags{}, px);
    if (!rendered.ok) {
        text.ok = false;
        if (text.error.empty()) text.error = rendered.error;
        return;
    }
    text.missingGlyphs += rendered.missingGlyphs;
    const CoverageSurface& coverage = rendered.coverage;
    if (coverage.width <= 0 || coverage.height <= 0) return;
    const TextMetrics m = text.engine->metrics(px);
    const int linesCount = std::max(1, (int)rendered.lineAdvances.size());
    const int y = textOriginY(box.y, box.h, m.lineHeight, linesCount);
    const Rect dest{x, y, coverage.width, coverage.height};
    const Rect visible = intersect(dest, ownBox);
    if (visible.w <= 0 || visible.h <= 0) return;
    if (visible == dest) {
        text.layers.push_back(TextLayer{dest, ownBox, color, coverage});
    } else {
        CoverageSurface cropped;
        cropped.width = visible.w;
        cropped.height = visible.h;
        cropped.stride = visible.w;
        cropped.pixels.assign((std::size_t)visible.w * (std::size_t)visible.h, 0);
        const int ox = visible.x - dest.x;
        const int oy = visible.y - dest.y;
        for (int row = 0; row < visible.h; ++row)
            for (int col = 0; col < visible.w; ++col)
                cropped.pixels[(std::size_t)row * (std::size_t)cropped.stride + (std::size_t)col] =
                    coverage.at(ox + col, oy + row);
        text.layers.push_back(TextLayer{visible, ownBox, color, std::move(cropped)});
    }
    const CoverageSurface& emitted = text.layers.back().coverage;
    for (int row = 0; row < emitted.height; ++row) {
        int col = 0;
        while (col < emitted.width) {
            if (emitted.at(col, row) < kOpaqueCoverage) {
                ++col;
                continue;
            }
            int run = 0;
            while (col + run < emitted.width &&
                   emitted.at(col + run, row) >= kOpaqueCoverage)
                ++run;
            const Rect r = intersect(Rect{visible.x + col, visible.y + row, run, 1}, ownBox);
            if (r.w > 0 && r.h > 0) paint.push_back(PaintRect{r, color});
            col += run;
        }
    }
}

// Element text at its usual inset: horizontal runs per glyph row for the
// bitmap font, face coverage for the engine, so both backends consume one
// paint list.
void appendText(std::vector<PaintRect>& paint, TextPainter& text, const Element& e, Rect box,
                Rect ancestorClip, Rgb inheritedColor, Rgb background) {
    if (e.text.empty() || e.style.text.hidden) return;
    const Rect textClip = intersect(box, ancestorClip);
    if (textClip.w <= 0 || textClip.h <= 0) return;
    const int x = box.x + kTextInset;
    const int y = box.y + kTextInset;
    const Rgb color = resolvedTextColor(e, inheritedColor, background);
    if (text.engine == nullptr) {
        // Bitmap path: unchanged M2 geometry/colour.
        appendTextRects(paint, e.text, x, y, intersect(e.rect, e.clip), theme::textPrimary());
        return;
    }
    appendEngineText(text, paint, e, box, ancestorClip, color);
}

void appendScreenPaintNode(std::vector<PaintRect>& paint, TextPainter& text, const Element& e,
                           std::string_view focusedId, const PoseSource& poseFor,
                           Rect inheritedClip, Rgb inheritedBackground, Rgb inheritedText) {
    if (!e.visible) return;
    const Rect clip = intersect(e.clip, inheritedClip);
    if (clip.w <= 0 || clip.h <= 0) return;
    Rect box = e.rect;
    Rgb background = inheritedBackground;
    Rgb textColor = inheritedText;
    if (e.focusable) {
        // Every focusable element animates: the outgoing target eases back
        // to neutral while the incoming one lifts (never only the focused one).
        const PosedBox posed = poseOf(e, focusedId, poseFor);
        const Rect shadow = intersect(posed.shadow, clip);
        box = intersect(posed.box, clip);
        if (box.w <= 0 || box.h <= 0) return;
        if (posed.hasShadow && shadow.w > 0 && shadow.h > 0)
            paint.push_back(PaintRect{shadow, theme::shadow()});
        background = posed.focused ? theme::buttonFocused() : elementFill(e, false);
        paint.push_back(PaintRect{box, background});
        textColor = posed.focused ? theme::focusedText() : inheritedText;
        appendText(paint, text, e, posed.box, clip, textColor, background);
    } else {
        if (e.style.background) {
            const Rect fill = intersect(box, clip);
            if (fill.w > 0 && fill.h > 0) {
                paint.push_back(PaintRect{fill, *e.style.background});
                background = *e.style.background;
            }
        }
        appendText(paint, text, e, box, clip, textColor, background);
    }
    for (const Element& child : e.children)
        appendScreenPaintNode(paint, text, child, focusedId, poseFor, clip, background, textColor);
}

// The legacy overlay walk: fills the focusable controls only, exactly as the
// M2 paint list has always done.
void appendScreenPaint(std::vector<PaintRect>& paint, TextPainter& text, const Element& root,
                       std::string_view focusedId, const PoseSource& poseFor) {
    appendScreenPaintNode(paint, text, root, focusedId, poseFor,
                          Rect{0, 0, theme::kCanvasWidth, theme::kCanvasHeight},
                          theme::surface(), theme::textPrimary());
}

// Compact shaped-glyph cache so animating screens (Detail version scroll,
// Search, TopBar, Settings, HUD) never re-run FreeType shaping every frame.
struct RelGlyph {
    int dx = 0;
    int dy = 0;
    Rect source;
};
struct ShapedCacheKey {
    const TextEngine* engine = nullptr;
    unsigned atlasRev = 0;
    int px = 0;
    int weight = 0;
    int maxWidth = 0;
    int boxW = 0;
    int boxH = 0;
    int flags = 0; // wrap, ellipsis, centered, alignRight, hasIcon
    int maxLines = 0;
    int spacing = 0;
    int iconReserve = 0;
    int pad = 0;
    std::string text;
    bool operator==(const ShapedCacheKey&) const = default;
};
struct ShapedCacheHash {
    std::size_t operator()(const ShapedCacheKey& k) const noexcept {
        std::size_t h = std::hash<const void*>{}(k.engine);
        auto mix = [&](std::size_t v) { h ^= v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2); };
        mix(k.atlasRev);
        mix(std::size_t(k.px) | (std::size_t(k.weight) << 16));
        mix(std::size_t(k.maxWidth) | (std::size_t(k.boxW) << 16));
        mix(std::size_t(k.boxH) | (std::size_t(k.flags) << 16));
        mix(std::size_t(k.maxLines) | (std::size_t(k.spacing) << 8) | (std::size_t(k.iconReserve) << 16));
        mix(std::hash<std::string>{}(k.text));
        return h;
    }
};

// One text run as atlas quads: the pen walks the cached advances, so each
// glyph is one quad and no coverage is expanded per pixel. Returns false when a
// glyph cannot be drawn (the atlas refuses to fake one).
bool appendGlyphQuads(std::vector<GlyphQuad>& quads, const TextEngine& engine, const Element& e,
                      Rect box, Rect clip, Rgb color, float subX = 0.0f, float subY = 0.0f) {
    if (e.label().empty() || e.style.text.hidden) return true;
    const int px = resolvedTextPx(e);
    const FontWeight weight = resolvedTextWeight(e);
    const TextStyle& ts = e.style.text;
    const int spacing = ts.letterSpacingPx;
    const bool hasIcon = e.style.icon != IconKind::None;
    const int iconSize = hasIcon ? (e.style.iconSize > 0 ? e.style.iconSize : std::min(26, box.h - 18)) : 0;
    const int iconGap = (hasIcon && !e.focusable) ? 14 : 10;
    const int iconReserve = hasIcon ? iconSize + iconGap : 0;
    const int pad = e.focusable && box.w > 220 && !e.style.centered ? 24 : kTextInset;
    const int maxWidth = std::max(0, box.w - 2 * pad - iconReserve);

    const bool cacheable = e.id != "text-entry-value" && e.label().size() <= 512;
    thread_local std::unordered_map<ShapedCacheKey, std::vector<RelGlyph>, ShapedCacheHash> shapeCache;
    thread_local const TextEngine* cachedEngine = nullptr;
    thread_local unsigned cachedEvictRev = 0;
    const unsigned curEvictRev = engine.atlas().evictionRevision();
    if (cachedEngine != &engine || cachedEvictRev != curEvictRev || shapeCache.size() > 512) {
        shapeCache.clear();
        cachedEngine = &engine;
        cachedEvictRev = curEvictRev;
    }
    ShapedCacheKey cacheKey;
    if (cacheable) {
        cacheKey.engine = &engine;
        cacheKey.atlasRev = curEvictRev;
        cacheKey.px = px;
        cacheKey.weight = static_cast<int>(weight);
        cacheKey.maxWidth = maxWidth;
        cacheKey.boxW = box.w;
        cacheKey.boxH = box.h;
        cacheKey.flags = (ts.wrap ? 1 : 0) | (ts.ellipsis ? 2 : 0) |
                         (e.style.centered ? 4 : 0) | (e.style.alignRight ? 8 : 0) |
                         (hasIcon ? 16 : 0);
        cacheKey.maxLines = ts.maxLines;
        cacheKey.spacing = spacing;
        cacheKey.iconReserve = iconReserve;
        cacheKey.pad = pad;
        cacheKey.text.assign(e.label());
        if (const auto it = shapeCache.find(cacheKey); it != shapeCache.end()) {
            for (const RelGlyph& rg : it->second) {
                const Rect dest{box.x + rg.dx, box.y + rg.dy, rg.source.w, rg.source.h};
                const Rect visible = intersect(dest, clip);
                if (visible.w > 0 && visible.h > 0)
                    quads.push_back(GlyphQuad{dest, clip, rg.source, color, 255, subX, subY});
            }
            return true;
        }
    }
    const std::size_t beforeCount = quads.size();
    std::vector<RelGlyph> shapedOut;
    auto recordCache = [&]() {
        if (!cacheable) return;
        // Additive atlas inserts never invalidate existing glyph cells; only
        // skip caching if an LRU eviction happened mid-shaping.
        if (engine.atlas().evictionRevision() != curEvictRev) return;
        shapeCache.emplace(std::move(cacheKey), std::move(shapedOut));
    };
    const auto measureLine = [&](std::string_view line) {
        int w = 0;
        std::size_t at = 0;
        char32_t prev = 0;
        while (at < line.size()) {
            const char32_t cp = nextUtf8(line, at);
            if (prev != 0) w += engine.kerning(prev, cp, px, weight) + spacing;
            w += engine.glyphAdvance(cp, px, weight);
            prev = cp;
        }
        return w;
    };
    int x = box.x + pad + (hasIcon && !e.style.centered ? iconReserve : 0);
    if (e.style.centered) {
        const int length = measureLine(e.label()) + iconReserve;
        x = box.x + std::max(kTextInset, (box.w - length) / 2) + iconReserve;
    } else if (e.style.alignRight) {
        const int length = measureLine(e.label());
        x = box.x + std::max(pad, box.w - pad - length);
    }
    const TextMetrics m = engine.metrics(px, weight);
    const auto pushLine = [&](std::string_view line, int baseline) {
        int penX = x;
        std::size_t at = 0;
        char32_t prev = 0;
        while (at < line.size()) {
            const char32_t cp = nextUtf8(line, at);
            if (prev != 0) penX += engine.kerning(prev, cp, px, weight) + spacing;
            const GlyphCell* cell = engine.glyph(cp, px, weight);
            if (cell == nullptr) return false;
            if (cell->w > 0 && cell->h > 0) {
                const Rect src{cell->x, cell->y, cell->w, cell->h};
                if (cacheable) shapedOut.push_back(RelGlyph{penX + cell->bearingX - box.x,
                                                            baseline - cell->bearingY - box.y, src});
                const Rect dest{penX + cell->bearingX, baseline - cell->bearingY, cell->w,
                                cell->h};
                const Rect visible = intersect(dest, clip);
                if (visible.w > 0 && visible.h > 0)
                    quads.push_back(GlyphQuad{dest, clip, src, color, 255, subX, subY});
            }
            penX += cell->advance;
            prev = cp;
        }
        return true;
    };
    if (ts.wrap) {
        const std::vector<std::string> lines =
            layoutTextLines(engine, e.label(), px, maxWidth, true, ts.ellipsis, ts.maxLines, weight);
        if (lines.empty()) return true;
        const int y = textOriginY(box.y, box.h, m.lineHeight, (int)lines.size());
        for (std::size_t i = 0; i < lines.size(); ++i) {
            const int baseline = y + (int)i * m.lineHeight + m.ascent;
            if (!pushLine(lines[i], baseline)) return false;
        }
        (void)beforeCount;
        recordCache();
        return true;
    }
    std::string_view content = e.label();
    if (e.id == "text-entry-value") {
        const auto caret = content.rfind('|');
        if (caret != content.npos) {
            auto start = caret;
            int available = maxWidth - engine.glyphAdvance('|', px, weight);
            if (caret + 1 < content.size()) available -= 2 * px;
            while (start > 0) {
                auto previous = start - 1;
                while (previous && (content[previous] & 0xc0) == 0x80) --previous;
                auto offset = previous;
                available -= engine.glyphAdvance(nextUtf8(content, offset), px, weight);
                if (available < 0) break;
                start = previous;
            }
            content.remove_prefix(start);
        }
    }
    int lineCount = 1;
    for (char c : content)
        if (c == '\n') ++lineCount;
    if (ts.maxLines > 0 && lineCount > ts.maxLines) lineCount = ts.maxLines;
    const int y = textOriginY(box.y, box.h, m.lineHeight, lineCount);
    const int ellipsisWidth =
        ts.ellipsis && maxWidth > 0 ? engine.glyphAdvance(0x2026, px, weight) : 0;
    std::size_t lineStart = 0;
    int lineIndex = 0;
    while (lineStart <= content.size() && lineIndex < lineCount) {
        const std::size_t newline = content.find('\n', lineStart);
        const std::size_t lineEnd =
            newline == std::string_view::npos ? content.size() : newline;
        const bool moreAfterLine = lineEnd < content.size();
        const bool forcedTruncated =
            ts.ellipsis && maxWidth > 0 && lineIndex + 1 == ts.maxLines && moreAfterLine;
        std::size_t prefixEnd = lineStart;
        int width = 0;
        bool overflow = false;
        {
            std::size_t at = lineStart;
            char32_t prev = 0;
            while (at < lineEnd) {
                const std::size_t before = at;
                const char32_t cp = nextUtf8(content.substr(0, lineEnd), at);
                const int advance = engine.glyphAdvance(cp, px, weight) +
                                    (prev != 0 ? engine.kerning(prev, cp, px, weight) + spacing : 0);
                if (maxWidth > 0 && width + advance > maxWidth) {
                    overflow = true;
                    break;
                }
                width += advance;
                prefixEnd = at;
                prev = cp;
                (void)before;
            }
        }
        const bool addEllipsis =
            (overflow || forcedTruncated) && ts.ellipsis && maxWidth > 0 &&
            ellipsisWidth <= maxWidth;
        if (addEllipsis) {
            prefixEnd = lineStart;
            int budget = maxWidth - ellipsisWidth;
            int used = 0;
            std::size_t at = lineStart;
            char32_t prev = 0;
            while (at < lineEnd) {
                const std::size_t before = at;
                const char32_t cp = nextUtf8(content.substr(0, lineEnd), at);
                const int advance = engine.glyphAdvance(cp, px, weight) +
                                    (prev != 0 ? engine.kerning(prev, cp, px, weight) + spacing : 0);
                if (used + advance > budget) {
                    at = before;
                    break;
                }
                used += advance;
                prefixEnd = at;
                prev = cp;
            }
        } else if (overflow) {
            prefixEnd = lineStart;
        }
        const int baseline = y + lineIndex * m.lineHeight + m.ascent;
        if (!pushLine(content.substr(lineStart, prefixEnd - lineStart), baseline)) return false;
        if (addEllipsis) {
            const GlyphCell* ellipsis = engine.glyph(0x2026, px, weight);
            if (ellipsis == nullptr) return false;
            int pen = x + measureLine(content.substr(lineStart, prefixEnd - lineStart));
            if (ellipsis->w > 0 && ellipsis->h > 0) {
                const Rect src{ellipsis->x, ellipsis->y, ellipsis->w, ellipsis->h};
                if (cacheable) shapedOut.push_back(RelGlyph{pen + ellipsis->bearingX - box.x,
                                                            baseline - ellipsis->bearingY - box.y, src});
                const Rect dest{pen + ellipsis->bearingX, baseline - ellipsis->bearingY,
                                ellipsis->w, ellipsis->h};
                const Rect visible = intersect(dest, clip);
                if (visible.w > 0 && visible.h > 0)
                    quads.push_back(GlyphQuad{dest, clip, src, color, 255, subX, subY});
            }
        }
        ++lineIndex;
        if (newline == std::string_view::npos) break;
        lineStart = newline + 1;
    }
    (void)beforeCount;
    recordCache();
    return true;
}

bool appendGlyphQuads(std::vector<GlyphQuad>& quads, const TextEngine& engine,
                      std::string_view text, int x, int y, Rect clip, Rgb color, int px) {
    const TextMetrics m = engine.metrics(px);
    int penX = x;
    int baseline = y + m.ascent;
    for (char32_t codepoint : decodeUtf8(text)) {
        if (codepoint == U'\n') {
            penX = x;
            baseline += m.lineHeight;
            continue;
        }
        const GlyphCell* cell = engine.glyph(codepoint, px);
        if (cell == nullptr) return false;
        if (cell->w > 0 && cell->h > 0) {
            const Rect dest{penX + cell->bearingX, baseline - cell->bearingY, cell->w, cell->h};
            const Rect visible = intersect(dest, clip);
            if (visible.w > 0 && visible.h > 0)
                quads.push_back(GlyphQuad{dest, clip, Rect{cell->x, cell->y, cell->w, cell->h},
                                          color});
        }
        penX += cell->advance;
    }
    return true;
}

} // namespace

void appendTextRects(std::vector<PaintRect>& paint, std::string_view text, int x, int y, Rect clip,
                     Rgb color, int scale) {
    for (const Rect& r : textRunRects(text, x, y, scale, clip)) paint.push_back(PaintRect{r, color});
}

std::vector<PaintRect> buildShellPaint(const Shell& shell, FrameTime now, Rgb clear) {
    return buildScreenPaint(shell.root(), shell.focusedId(),
                            [&shell, now](std::string_view id) { return shell.pose(id, now); }, clear);
}

std::vector<PaintRect> buildScreenPaint(const Element& root, std::string_view focusedId,
                                        const PoseSource& poseFor, Rgb clear) {
    return buildScreenPaintList(root, focusedId, poseFor, clear, {}).paint;
}

std::vector<PaintRect> buildOverlayPaint(const Element& root, std::string_view focusedId,
                                         const PoseSource& poseFor) {
    std::vector<PaintRect> paint;
    TextPainter text;
    appendScreenPaint(paint, text, root, focusedId, poseFor);
    return paint;
}

ShellPaintList buildShellPaintList(const Shell& shell, FrameTime now, Rgb clear,
                                   const TextPaintOptions& options) {
    return buildScreenPaintList(shell.root(), shell.focusedId(),
                                [&shell, now](std::string_view id) { return shell.pose(id, now); },
                                clear, options);
}

ShellPaintList buildScreenPaintList(const Element& root, std::string_view focusedId,
                                    const PoseSource& poseFor, Rgb clear,
                                    const TextPaintOptions& options) {
    ShellPaintList list;
    list.paint.push_back(PaintRect{Rect{0, 0, theme::kCanvasWidth, theme::kCanvasHeight}, clear});
    TextPainter text;
    text.engine = options.engine;
    if (text.engine != nullptr && !text.engine->ready()) {
        // An engine that never loaded its face is a failure to report, not a
        // reason to quietly draw the bitmap font underneath.
        list.textOk = false;
        list.textError = text.engine->error();
    }
    appendScreenPaint(list.paint, text, root, focusedId, poseFor);
    list.textLayers = std::move(text.layers);
    list.textOk = list.textOk && text.ok;
    if (list.textError.empty()) list.textError = text.error;
    list.missingGlyphs = text.missingGlyphs;
    return list;
}

void FramePainter::beginFrame() {
    if (pinnedEngine_ != nullptr) {
        pinnedEngine_->endFrame();
        pinnedEngine_ = nullptr;
    }
    rectangles_.clear();
    glyphs_.clear();
    textOk_ = true;
    textError_.clear();
}

void FramePainter::appendNode(const Element& e, const PaintContext& context, Rect inheritedClip,
                              Rgb inheritedBackground, Rgb inheritedText,
                              float inheritedOffsetX, float inheritedOffsetY) {
    const PoseSource neutral = [](std::string_view) { return FocusPose{}; };
    const PoseSource& poseFor = context.pose != nullptr ? *context.pose : neutral;
    if (!e.style.visible) return;
    const FocusPose nodePose = poseFor(e.id);
    const float totalOffsetX = inheritedOffsetX + nodePose.offsetX;
    const float totalOffsetY = inheritedOffsetY + nodePose.offsetY;
    if (!e.visible && totalOffsetX == 0.0f && totalOffsetY == 0.0f) return;
    const Rect clip = intersect(e.clip, inheritedClip);
    if (clip.w <= 0 || clip.h <= 0) return;

    Rect box = e.rect;
    const int offX = (int)std::lround(totalOffsetX);
    const int offY = (int)std::lround(totalOffsetY);
    const float subX = totalOffsetX - float(offX);
    const float subY = totalOffsetY - float(offY);
    if (offX != 0) box.x += offX;
    if (offY != 0) box.y += offY;
    Rgb background = inheritedBackground;
    Rgb textColor = inheritedText;
    const auto kind = e.style.decoration;
    const auto art = [&](bool hero) -> std::shared_ptr<const Image> {
        if (e.style.inlineImage) return e.style.inlineImage;
        return context.artwork && !e.style.artwork.empty()
            ? context.artwork(e.style.artwork, hero) : nullptr;
    };
    const auto tint = [&] {
        constexpr Rgb palette[] = {{44, 78, 108}, {104, 58, 56}, {42, 86, 82}, {88, 66, 114},
                                   {56, 68, 116}, {116, 86, 60}, {48, 76, 98}};
        uint32_t hash = 2166136261u;
        for (unsigned char c : e.text) hash = (hash ^ c) * 16777619u;
        return palette[hash % std::size(palette)];
    };
    bool isFocused = false;
    bool focusedLightInk = false;
    bool suppressText = false;
    if (kind == Decoration::Hero && !theme::highContrast()) {
        PaintRect hero;
        hero.rect = {0, 0, theme::kCanvasWidth, theme::kCanvasHeight};
        hero.color = tint();
        hero.decoration = Decoration::Hero;
        hero.image = art(true);
        hero.artworkPending = !e.style.artwork.empty() && !hero.image;
        rectangles_.push_back(std::move(hero));
    } else if (kind == Decoration::Logo) {
        if (const auto logo = art(false); logo && logo->width > 0 && logo->height > 0) {
            const int maxW = std::min(box.w, 560);
            const int maxH = box.h;
            if (maxW > 0 && maxH > 0) {
                const float scale = std::min(float(maxW) / float(logo->width),
                                             float(maxH) / float(logo->height));
                const int fitW = std::max(1, int(std::lround(float(logo->width) * scale)));
                const int fitH = std::max(1, int(std::lround(float(logo->height) * scale)));
                const Rect fit{box.x, box.y + std::max(0, (box.h - fitH) / 2), fitW, fitH};
                const Rect fill = intersect(fit, clip);
                if (fill.w > 0 && fill.h > 0) {
                    PaintRect cmd;
                    cmd.rect = fill;
                    cmd.color = Rgb{255, 255, 255};
                    cmd.alpha = e.style.opacity;
                    cmd.radius = 0;
                    cmd.decoration = Decoration::Image;
                    cmd.image = logo;
                    cmd.fullHeight = fit.h;
                    rectangles_.push_back(std::move(cmd));
                    suppressText = true;
                }
            }
        }
    } else if (kind == Decoration::Image) {
        const Rect fill = intersect(box, clip);
        if (fill.w <= 0 || fill.h <= 0) return;
        PaintRect cmd;
        cmd.rect = fill;
        cmd.color = e.style.background.value_or(Rgb{255, 255, 255});
        cmd.alpha = e.style.opacity;
        cmd.radius = e.style.radius >= 0 ? e.style.radius : 16;
        cmd.decoration = Decoration::Image;
        cmd.image = art(false);
        cmd.fullHeight = fill.h;
        rectangles_.push_back(std::move(cmd));
    } else if (kind == Decoration::Scrim) {
        const Rect fill = intersect(box, clip);
        if (fill.w <= 0 || fill.h <= 0) return;
        PaintRect cmd;
        cmd.rect = fill;
        cmd.color = e.style.background.value_or(Rgb{0, 0, 0});
        cmd.alpha = e.style.opacity;
        cmd.color2 = e.style.background2.value_or(Rgb{11, 12, 16});
        cmd.alpha2 = e.style.opacity2;
        cmd.gradient = e.style.gradient == GradientDir::None ? GradientDir::Vertical : e.style.gradient;
        cmd.radius = e.style.radius >= 0 ? e.style.radius : 0;
        rectangles_.push_back(std::move(cmd));
    } else if (kind == Decoration::Cover) {
        const auto posed = poseOf(e, context.focusedId, poseFor, inheritedOffsetX, inheritedOffsetY);
        isFocused = posed.focused;
        box = intersect(posed.box, clip);
        if (box.w <= 0 || box.h <= 0) return;
        const int radius = e.style.radius >= 0 ? e.style.radius : (box.w > 240 ? 18 : 14);
        PaintRect cmd;
        cmd.rect = box;
        if (posed.hasSubpixel && box == posed.box) {
            cmd.useFloatRect = true;
            cmd.fx = posed.fx;
            cmd.fy = posed.fy;
            cmd.fw = posed.fw;
            cmd.fh = posed.fh;
        }
        cmd.color = tint();
        cmd.radius = radius;
        cmd.decoration = Decoration::Cover;
        cmd.image = art(false);
        cmd.stroke = 0;
        cmd.focusAmount = posed.focusAmount;
        cmd.fullHeight = posed.box.h;
        // High contrast uses an outer yellow ring; normal mode uses Apple TV's
        // directional specular rim (driven by focusAmount) + deep elevation shadow.
        if (posed.focused && theme::highContrast()) {
            PaintRect ring;
            ring.rect = {box.x - 6, box.y - 6, box.w + 12, box.h + 12};
            ring.color = theme::buttonFocused();
            ring.radius = radius + 6;
            rectangles_.push_back(std::move(ring));
        } else if (posed.focusAmount > 0.02f) {
            cmd.shadowSize = 30.0f * posed.focusAmount;
            cmd.shadowAlpha = static_cast<uint8_t>(std::lround(205.0f * posed.focusAmount));
            cmd.shadowOffsetY = 15.0f * posed.focusAmount;
        } else {
            // Quiet hairline rim at rest, zero shadow overdraw on unfocused cards.
            cmd.borderColor = Rgb{255, 255, 255};
            cmd.borderAlpha = 26;
            cmd.borderWidth = 1.0f;
        }
        rectangles_.push_back(std::move(cmd));
    } else if (e.focusable) {
        const PosedBox posed = poseOf(e, context.focusedId, poseFor, inheritedOffsetX, inheritedOffsetY);
        isFocused = posed.focused;
        box = intersect(posed.box, clip);
        if (box.w <= 0 || box.h <= 0) return;
        // Full-width scrub bar: keep translucent rail contrast on focus instead
        // of flooding the entire 1744px bar solid white, and thicken in place.
        if (e.id == "player-hud-track") {
            if (posed.focused) {
                box.y -= 2;
                box.h += 4;
            }
            PaintRect cmd;
            cmd.rect = box;
            cmd.color = e.style.background.value_or(Rgb{255, 255, 255});
            cmd.alpha = posed.focused ? 112 : e.style.opacity;
            cmd.radius = box.h / 2;
            if (posed.focused) {
                cmd.shadowSize = 10.0f;
                cmd.shadowAlpha = 90;
                cmd.shadowOffsetY = 2.0f;
                cmd.borderColor = Rgb{255, 255, 255};
                cmd.borderAlpha = 88;
                cmd.borderWidth = 1.0f;
            }
            rectangles_.push_back(std::move(cmd));
            background = cmd.color;
        } else if (posed.focused && (e.style.focusStyle == FocusStyle::LuminousGlass || e.rect.w >= 350) &&
                   !theme::highContrast()) {
            // Wide rows, search capsules, and settings inputs use a refined
            // luminous frosted-glass highlight instead of a blinding white slab.
            const int radius = e.style.radius >= 0 ? e.style.radius : std::min(16, box.h / 2);
            PaintRect cmd;
            cmd.rect = box;
            if (posed.hasSubpixel && box == posed.box) {
                cmd.useFloatRect = true;
                cmd.fx = posed.fx;
                cmd.fy = posed.fy;
                cmd.fw = posed.fw;
                cmd.fh = posed.fh;
            }
            cmd.decoration = Decoration::Glass;
            cmd.focusAmount = 1.0f;
            cmd.color = Rgb{70, 81, 102};
            cmd.alpha = 242;
            cmd.color2 = Rgb{44, 51, 65};
            cmd.alpha2 = 242;
            cmd.gradient = GradientDir::Vertical;
            cmd.radius = std::min(box.h/2, std::max(radius, 26));
            cmd.shadowSize = 16.0f;
            cmd.shadowAlpha = 30;
            cmd.shadowOffsetY = 4.0f;
            cmd.borderColor = Rgb{236, 243, 255};
            cmd.borderAlpha = 178;
            cmd.borderWidth = 2.0f;
            rectangles_.push_back(std::move(cmd));
            background = Rgb{46, 54, 74};
            textColor = theme::kTextOnDark;
            focusedLightInk = true;
        } else {
        const bool tab = kind == Decoration::Tab;
        const bool circle = kind == Decoration::Circle;
        const bool capsule = tab || kind == Decoration::Action || circle;
        const int radius = e.style.radius >= 0
                               ? e.style.radius
                               : (capsule ? box.h / 2 : std::min(14, box.h / 3));
        background = posed.focused ? theme::topBarFocused()
                                   : e.style.background.value_or(theme::surfaceRaised());
        if (!posed.focused && e.style.opacity < 200) {
            // Translucent Liquid Glass pills blend over the dark scene/scrim;
            // pick ink against the composited effective tone instead of the raw
            // white tint colour.
            const float a = float(e.style.opacity) / 255.0f;
            const Rgb base = context.background;
            background = Rgb{
                std::uint8_t(std::lround(background.r * a + base.r * (1.0f - a))),
                std::uint8_t(std::lround(background.g * a + base.g * (1.0f - a))),
                std::uint8_t(std::lround(background.b * a + base.b * (1.0f - a))),
            };
        }
        if (posed.focused) textColor = theme::kTextOnLight;
        const bool drawFill = (!tab || posed.focused || background != theme::topBarRest()) &&
                              (posed.focused || e.style.opacity > 0);
        if (drawFill) {
            PaintRect cmd;
            cmd.rect = box;
            if (posed.hasSubpixel && box == posed.box) {
                cmd.useFloatRect = true;
                cmd.fx = posed.fx;
                cmd.fy = posed.fy;
                cmd.fw = posed.fw;
                cmd.fh = posed.fh;
            }
            cmd.color = posed.focused ? theme::topBarFocused()
                                      : e.style.background.value_or(theme::surfaceRaised());
            cmd.alpha = posed.focused ? 255 : e.style.opacity;
            cmd.radius = radius;
            if (!posed.focused && kind == Decoration::Glass) {
                cmd.decoration = Decoration::Glass;
            }
            if (e.style.gradient != GradientDir::None && e.style.background2 && !posed.focused) {
                cmd.color2 = *e.style.background2;
                cmd.alpha2 = e.style.opacity2;
                cmd.gradient = e.style.gradient;
            }
            if (posed.focused) {
                cmd.shadowSize = 18.0f;
                cmd.shadowAlpha = 88;
                cmd.shadowOffsetY = 4.0f;
                cmd.borderColor = Rgb{255, 255, 255};
                cmd.borderAlpha = theme::highContrast() ? 255 : 0;
                cmd.borderWidth = theme::highContrast() ? 3.0f : 0.0f;
            } else if (e.style.borderAlpha > 0) {
                cmd.borderColor = e.style.borderColor.value_or(Rgb{255, 255, 255});
                cmd.borderAlpha = e.style.borderAlpha;
                cmd.borderWidth = float(std::max(1, e.style.borderWidth));
            } else {
                cmd.borderColor = Rgb{255, 255, 255};
                cmd.borderAlpha = 22;
                cmd.borderWidth = 1.0f;
            }
            rectangles_.push_back(std::move(cmd));
        }
        }
    } else if (e.style.background && kind != Decoration::Navigation) {
        const bool trackFocused = context.focusedId == "player-hud-track";
        if (trackFocused) {
            if (e.id == "player-hud-progress" || e.id == "player-hud-scrub-marker" ||
                e.id.rfind("player-hud-chapter-tick-", 0) == 0) {
                box.y -= 2;
                box.h += 4;
            } else if (e.id == "player-hud-playhead") {
                box.x -= 4;
                box.y -= 4;
                box.w += 8;
                box.h += 8;
            }
        }
        const Rect fill = intersect(box, clip);
        if (fill.w <= 0 || fill.h <= 0) return;
        const bool isPanel = kind == Decoration::Panel || kind == Decoration::Glass;
        PaintRect cmd;
        cmd.rect = fill;
        if ((subX != 0.0f || subY != 0.0f) && fill == box) {
            cmd.useFloatRect = true;
            cmd.fx = float(fill.x) + subX;
            cmd.fy = float(fill.y) + subY;
            cmd.fw = float(fill.w);
            cmd.fh = float(fill.h);
        }
        cmd.color = *e.style.background;
        cmd.alpha = e.style.opacity;
        cmd.radius = (trackFocused && (e.id == "player-hud-progress" || e.id == "player-hud-playhead"))
                         ? fill.h / 2
                         : (e.style.radius >= 0 ? e.style.radius
                            : (kind == Decoration::Panel ? 26 : (kind == Decoration::Glass ? 20 : 0)));
        if (e.id == "player-hud-playhead") {
            cmd.shadowSize = trackFocused ? 14.0f : 8.0f;
            cmd.shadowAlpha = trackFocused ? 185 : 120;
            cmd.shadowOffsetY = trackFocused ? 3.0f : 2.0f;
        }
        if (e.style.gradient != GradientDir::None && e.style.background2) {
            cmd.color2 = *e.style.background2;
            cmd.alpha2 = e.style.opacity2;
            cmd.gradient = e.style.gradient;
        }
        if (isPanel) {
            if (kind == Decoration::Glass) cmd.decoration = Decoration::Glass;
            cmd.shadowSize = 30.0f;
            cmd.shadowAlpha = 30;
            cmd.shadowOffsetY = 6.0f;
            cmd.borderColor = e.style.borderColor.value_or(Rgb{255, 255, 255});
            cmd.borderAlpha = e.style.borderAlpha > 0 ? e.style.borderAlpha : 30;
            cmd.borderWidth = e.style.borderWidth > 0 ? float(e.style.borderWidth) : 1.0f;
        } else if (e.style.borderAlpha > 0) {
            cmd.borderColor = e.style.borderColor.value_or(Rgb{255, 255, 255});
            cmd.borderAlpha = e.style.borderAlpha;
            cmd.borderWidth = float(std::max(1, e.style.borderWidth));
        }
        rectangles_.push_back(std::move(cmd));
        background = *e.style.background;
    }

    // Optional resolution-independent SDF vector icon
    if (e.style.icon != IconKind::None) {
        const int sz = e.style.iconSize > 0
                           ? e.style.iconSize
                           : std::max(14, std::min(28, std::min(box.w, box.h) - 16));
        const bool hasText = !e.text.empty() && !e.style.text.hidden;
        int ix = box.x + (box.w - sz) / 2;
        int iy = box.y + (box.h - sz) / 2;
        if (hasText && context.engine != nullptr && context.engine->ready()) {
            const int px = resolvedTextPx(e);
            const FontWeight w = resolvedTextWeight(e);
            const int textW = context.engine->measureUtf8(e.label(), px, w).width;
            if (e.style.centered) {
                ix = box.x + std::max(kTextInset, (box.w - (sz + 10 + textW)) / 2);
            } else {
                ix = box.x + (e.focusable && box.w > 220 ? 24 : (e.focusable ? 12 : kTextInset));
            }
        }
        PaintRect ic;
        ic.rect = {ix, iy, sz, sz};
        if (subX != 0.0f || subY != 0.0f) {
            ic.useFloatRect = true;
            ic.fx = float(ix) + subX;
            ic.fy = float(iy) + subY;
            ic.fw = float(sz);
            ic.fh = float(sz);
        }
        ic.icon = e.style.icon;
        ic.iconColor = (isFocused && !focusedLightInk)
                           ? theme::kTextOnLight
                           : (focusedLightInk
                                  ? theme::kTextOnDark
                                  : e.style.iconColor.value_or(
                                        resolvedTextColor(e, textColor, background)));
        ic.iconAlpha = 255;
        rectangles_.push_back(std::move(ic));
    }

    if (!suppressText && !e.text.empty() && !e.style.text.hidden) {
        const Rgb color =
            focusedLightInk ? theme::kTextOnDark : resolvedTextColor(e, textColor, background);
        if (context.engine == nullptr) {
            const int x = box.x + kTextInset;
            const int y = box.y + kTextInset;
            appendTextRects(rectangles_, e.label(), x, y, intersect(box, clip), color);
        } else {
            if (context.engine->ready()) {
                if (pinnedEngine_ == nullptr) {
                    context.engine->beginFrame();
                    pinnedEngine_ = context.engine;
                }
                const Rect ownClip = intersect(box, clip);
                if (!appendGlyphQuads(glyphs_, *context.engine, e, box, ownClip, color, subX,
                                      subY)) {
                    textOk_ = false;
                    if (textError_.empty()) textError_ = "glyph rasterization failed";
                }
            }
        }
    }
    for (const Element& child : e.children)
        appendNode(child, context, clip, background, textColor, totalOffsetX, totalOffsetY);
}

void FramePainter::append(const Element& element, const PaintContext& context) {
    if (context.engine != nullptr && !context.engine->ready()) {
        textOk_ = false;
        if (textError_.empty())
            textError_ = context.engine->error().empty() ? "text engine is not ready"
                                                         : context.engine->error();
    }
    const Rect rootClip{0, 0, theme::kCanvasWidth, theme::kCanvasHeight};
    const Rgb rootBackground = context.background;
    appendNode(element, context, rootClip, rootBackground, context.text);
}

UiFrame FramePainter::finish() {
    if (pinnedEngine_ != nullptr) {
        pinnedEngine_->endFrame();
        pinnedEngine_ = nullptr;
    }
    return UiFrame{rectangles_, glyphs_};
}

} // namespace ui
