#include "ui/shell_paint.hpp"

#include <algorithm>
#include <cmath>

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
    Rect shadow;
    bool hasShadow = false;
    bool focused = false;
};

PosedBox poseOf(const Element& e, std::string_view focusedId, const PoseSource& poseFor) {
    const FocusPose pose = poseFor(e.id);
    Rect r = e.rect;
    const int cx = r.x + r.w / 2;
    const int cy = r.y + r.h / 2;
    r.w = (int)std::lround(r.w * pose.scale);
    r.h = (int)std::lround(r.h * pose.scale);
    r.x = cx - r.w / 2;
    r.y = cy - r.h / 2 - (int)std::lround(pose.liftPx);
    const int shadow = (int)std::lround(pose.shadowOffsetPx);
    PosedBox box;
    box.box = r;
    box.shadow = Rect{r.x, r.y + shadow, r.w, r.h};
    box.hasShadow = shadow > 0;
    box.focused = e.id == focusedId;
    return box;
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
                                         int maxLines) {
    if (content.empty()) return {};
    std::vector<std::string> lines =
        (wrap && maxWidth > 0) ? wrapText(engine, content, maxWidth, px)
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
                lines[i] = ellipsizeText(engine, lines[i], maxWidth, px);
                continue;
            }
            lines[i] = ellipsizeText(engine, lines[i] + "\xE2\x80\xA6", maxWidth, px);
        }
    }
    return lines;
}

int textLineLimit(int boxHeight, int lineHeight, int requested) {
    const int fits = std::max(1, boxHeight / std::max(1, lineHeight));
    return requested > 0 ? std::min(fits, requested) : fits;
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

std::string_view editableViewport(const TextEngine& engine, const Element& e,
                                  int maxWidth, int px) {
    std::string_view content = e.text;
    if (e.id != "text-entry-value" && e.id != "search-query") return content;
    const auto caret = content.rfind('|');
    if (caret == content.npos) return content;
    auto start = caret;
    int remaining = maxWidth - engine.glyphAdvance('|', px);
    if (caret + 1 < content.size()) remaining -= 2 * px;
    while (start > 0) {
        auto previous = start - 1;
        while (previous && (content[previous] & 0xc0) == 0x80) --previous;
        auto offset = previous;
        remaining -= engine.glyphAdvance(nextUtf8(content, offset), px);
        if (remaining < 0) break;
        start = previous;
    }
    content.remove_prefix(start);
    return content;
}

void appendEngineText(TextPainter& text, std::vector<PaintRect>& paint, const Element& e,
                      Rect box, Rect ancestorClip, Rgb color) {
    if (e.text.empty() || e.style.text.hidden) return;
    const Rect ownBox = intersect(box, ancestorClip);
    if (ownBox.w <= 0 || ownBox.h <= 0) return;
    const int x = box.x + kTextInset;
    const int maxWidth = std::max(0, box.w - 2 * kTextInset);
    if (!maxWidth) return;
    const int px = resolvedTextPx(e);
    const TextStyle& ts = e.style.text;
    const TextMetrics m = text.engine->metrics(px);
    const std::vector<std::string> lines =
        layoutTextLines(*text.engine, editableViewport(*text.engine, e, maxWidth, px),
                        px, maxWidth, ts.wrap, ts.ellipsis,
                        textLineLimit(box.h, m.lineHeight, ts.maxLines));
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

// One text run as atlas quads: the pen walks the cached advances, so each
// glyph is one quad and no coverage is expanded per pixel. Returns false when a
// glyph cannot be drawn (the atlas refuses to fake one).
bool appendGlyphQuads(std::vector<GlyphQuad>& quads, const TextEngine& engine, const Element& e,
                      Rect box, Rect clip, Rgb color) {
    if (e.text.empty() || e.style.text.hidden) return true;
    const int px = resolvedTextPx(e);
    const TextStyle& ts = e.style.text;
    const int pad = e.focusable && box.w > 220 && !e.style.centered ? 22 : kTextInset;
    const int maxWidth = std::max(0, box.w - 2*pad);
    if (!maxWidth) return true;
    int x = box.x + pad;
    if (e.style.centered) {
        const int length = measureTextWidth(engine, e.text, px);
        x += std::max(0, (maxWidth-length)/2);
    }
    const TextMetrics m = engine.metrics(px);
    const int limit = textLineLimit(box.h, m.lineHeight, ts.maxLines);
    const auto pushLine = [&](std::string_view line, int baseline) {
        int penX = x;
        std::size_t at = 0;
        while (at < line.size()) {
            const char32_t cp = nextUtf8(line, at);
            const GlyphCell* cell = engine.glyph(cp, px);
            if (cell == nullptr) return false;
            if (cell->w > 0 && cell->h > 0) {
                const Rect dest{penX + cell->bearingX, baseline - cell->bearingY, cell->w,
                                cell->h};
                const Rect visible = intersect(dest, clip);
                if (visible.w > 0 && visible.h > 0)
                    quads.push_back(GlyphQuad{dest, clip, Rect{cell->x, cell->y, cell->w, cell->h},
                                              color});
            }
            penX += cell->advance;
        }
        return true;
    };
    if (ts.wrap) {
        const std::vector<std::string> lines =
            layoutTextLines(engine, e.text, px, maxWidth, true, ts.ellipsis, limit);
        if (lines.empty()) return true;
        const int y = textOriginY(box.y, box.h, m.lineHeight, (int)lines.size());
        for (std::size_t i = 0; i < lines.size(); ++i) {
            const int baseline = y + (int)i * m.lineHeight + m.ascent;
            if (!pushLine(lines[i], baseline)) return false;
        }
        return true;
    }
    // Non-wrapped labels (the common case) are laid out directly from the
    // source bytes without building temporary strings or per-frame vectors, so
    // a warm frame performs no heap allocation for text layout.
    // Scroll a long editable line with its caret. Keep the underlying value
    // intact for edits; this is the same viewport as the software painter.
    const std::string_view content = editableViewport(engine, e, maxWidth, px);
    int lineCount = 1;
    for (char c : content)
        if (c == '\n') ++lineCount;
    if (lineCount > limit) lineCount = limit;
    const int y = textOriginY(box.y, box.h, m.lineHeight, lineCount);
    const int ellipsisWidth =
        ts.ellipsis && maxWidth > 0 ? engine.glyphAdvance(0x2026, px) : 0;
    std::size_t lineStart = 0;
    int lineIndex = 0;
    while (lineStart <= content.size() && lineIndex < lineCount) {
        const std::size_t newline = content.find('\n', lineStart);
        const std::size_t lineEnd =
            newline == std::string_view::npos ? content.size() : newline;
        const bool moreAfterLine = lineEnd < content.size();
        const bool forcedTruncated =
            ts.ellipsis && lineIndex + 1 == limit && moreAfterLine;
        // Find the displayed prefix. If measurement overflows (or the label
        // truncates remaining lines), reserve room for U+2026.
        std::size_t prefixEnd = lineStart;
        int width = 0;
        bool overflow = false;
        {
            std::size_t at = lineStart;
            while (at < lineEnd) {
                const std::size_t before = at;
                const char32_t cp = nextUtf8(content.substr(0, lineEnd), at);
                const int advance = engine.glyphAdvance(cp, px);
                if (maxWidth > 0 && width + advance > maxWidth) {
                    overflow = true;
                    break;
                }
                width += advance;
                prefixEnd = at;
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
            while (at < lineEnd) {
                const std::size_t before = at;
                const char32_t cp = nextUtf8(content.substr(0, lineEnd), at);
                const int advance = engine.glyphAdvance(cp, px);
                if (used + advance > budget) {
                    at = before;
                    break;
                }
                used += advance;
                prefixEnd = at;
            }
        }
        const int baseline = y + lineIndex * m.lineHeight + m.ascent;
        if (!pushLine(content.substr(lineStart, prefixEnd - lineStart), baseline)) return false;
        if (addEllipsis) {
            const GlyphCell* ellipsis = engine.glyph(0x2026, px);
            if (ellipsis == nullptr) return false;
            const int penX = x + std::min(width, maxWidth - ellipsisWidth);
            // Recompute pen position of the fitted prefix to place the ellipsis.
            int pen = x;
            std::size_t at = lineStart;
            while (at < prefixEnd) {
                const char32_t cp = nextUtf8(content.substr(0, prefixEnd), at);
                pen += engine.glyphAdvance(cp, px);
            }
            (void)penX;
            if (ellipsis->w > 0 && ellipsis->h > 0) {
                const Rect dest{pen + ellipsis->bearingX, baseline - ellipsis->bearingY,
                                ellipsis->w, ellipsis->h};
                const Rect visible = intersect(dest, clip);
                if (visible.w > 0 && visible.h > 0)
                    quads.push_back(GlyphQuad{dest, clip,
                                              Rect{ellipsis->x, ellipsis->y, ellipsis->w,
                                                   ellipsis->h},
                                              color});
            }
        }
        ++lineIndex;
        if (newline == std::string_view::npos) break;
        lineStart = newline + 1;
    }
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
                              Rgb inheritedBackground, Rgb inheritedText) {
    if (!e.visible) return;
    const Rect clip = intersect(e.clip, inheritedClip);
    if (clip.w <= 0 || clip.h <= 0) return;
    const PoseSource neutral = [](std::string_view) { return FocusPose{}; };
    const PoseSource& poseFor = context.pose != nullptr ? *context.pose : neutral;

    Rect box = e.rect;
    Rgb background = inheritedBackground;
    Rgb textColor = inheritedText;
    const auto kind = e.style.decoration;
    const auto art = [&](bool hero) {
        return context.artwork && !e.style.artwork.empty()
            ? context.artwork(e.style.artwork, hero) : nullptr;
    };
    const auto tint = [&] {
        constexpr Rgb palette[] = {{62,101,127},{126,81,75},{62,105,98},{112,89,133},
                                   {78,87,135},{138,110,82},{64,96,116}};
        uint32_t hash = 2166136261u;
        for (unsigned char c : e.text) hash = (hash ^ c)*16777619u;
        return palette[hash % std::size(palette)];
    };
    if (kind == Decoration::Hero && !theme::highContrast()) {
        rectangles_.push_back({{0,0,theme::kCanvasWidth,790},tint(),0,kind,art(true)});
    } else if (kind == Decoration::Cover) {
        const auto posed = poseOf(e,context.focusedId,poseFor);
        box = intersect(posed.box,clip);
        if (box.w <= 0 || box.h <= 0) return;
        const int radius = box.w > 240 ? 23 : 16;
        if (posed.focused && theme::highContrast())
            rectangles_.push_back({{box.x-6,box.y-6,box.w+12,box.h+12},theme::buttonFocused(),radius+6});
        rectangles_.push_back({box,tint(),radius,kind,art(false),posed.focused ? 4 : 0,posed.box.h});
    } else if (e.focusable) {
        const PosedBox posed = poseOf(e, context.focusedId, poseFor);
        box = intersect(posed.box, clip);
        if (box.w <= 0 || box.h <= 0) return;
        const bool tab = kind == Decoration::Tab;
        const bool capsule = tab || kind == Decoration::Action;
        const int radius = capsule ? box.h/2 : std::min(16,box.h/3);
        background = posed.focused ? theme::topBarFocused() :
                     e.style.background.value_or(theme::surfaceRaised());
        if (posed.focused) textColor = theme::kTextOnLight;
        if (!tab || posed.focused || background != theme::topBarRest())
            rectangles_.push_back({box,background,radius});
    } else if (e.style.background && kind != Decoration::Navigation) {
        const Rect fill = intersect(box, clip);
        if (fill.w <= 0 || fill.h <= 0) return;
        rectangles_.push_back({fill,*e.style.background,kind == Decoration::Panel ? 28 : 0});
        background = *e.style.background;
    }

    if (!e.text.empty() && !e.style.text.hidden) {
        const Rgb color = resolvedTextColor(e, textColor, background);
        if (context.engine == nullptr) {
            const int x = box.x + kTextInset;
            const int y = box.y + kTextInset;
            appendTextRects(rectangles_, e.text, x, y, intersect(box, clip), color);
        } else {
            if (context.engine->ready()) {
                if (pinnedEngine_ == nullptr) {
                    context.engine->beginFrame();
                    pinnedEngine_ = context.engine;
                }
                const Rect ownClip = intersect(box, clip);
                if (!appendGlyphQuads(glyphs_, *context.engine, e, box, ownClip, color)) {
                    textOk_ = false;
                    if (textError_.empty()) textError_ = "glyph rasterization failed";
                }
            }
        }
    }
    for (const Element& child : e.children)
        appendNode(child, context, clip, background, textColor);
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
