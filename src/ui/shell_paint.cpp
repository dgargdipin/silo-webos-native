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

void appendEngineText(TextPainter& text, std::vector<PaintRect>& paint, std::string_view content,
                      int x, int y, Rect clip, Rgb color) {
    const RenderedText rendered = text.engine->renderUtf8(content, 0, RenderFlags{});
    if (!rendered.ok) {
        text.ok = false;
        if (text.error.empty()) text.error = rendered.error;
        return;
    }
    text.missingGlyphs += rendered.missingGlyphs;
    const CoverageSurface& coverage = rendered.coverage;
    if (coverage.width <= 0 || coverage.height <= 0) return;
    text.layers.push_back(
        TextLayer{Rect{x, y, coverage.width, coverage.height}, clip, color, coverage});
    for (int row = 0; row < coverage.height; ++row) {
        int col = 0;
        while (col < coverage.width) {
            if (coverage.at(col, row) < kOpaqueCoverage) {
                ++col;
                continue;
            }
            int run = 0;
            while (col + run < coverage.width && coverage.at(col + run, row) >= kOpaqueCoverage)
                ++run;
            const Rect r = intersect(Rect{x + col, y + row, run, 1}, clip);
            if (r.w > 0 && r.h > 0) paint.push_back(PaintRect{r, color});
            col += run;
        }
    }
}

// Element text at its usual inset: horizontal runs per glyph row for the
// bitmap font, face coverage for the engine, so both backends consume one
// paint list.
void appendText(std::vector<PaintRect>& paint, TextPainter& text, const Element& e) {
    if (e.text.empty()) return;
    const Rect clip = intersect(e.rect, e.clip);
    const int x = e.rect.x + kTextInset;
    const int y = e.rect.y + kTextInset;
    if (text.engine == nullptr) {
        appendTextRects(paint, e.text, x, y, clip, theme::textPrimary());
        return;
    }
    appendEngineText(text, paint, e.text, x, y, clip, theme::textPrimary());
}

// The legacy overlay walk: fills the focusable controls only, exactly as the
// M2 paint list has always done.
void appendScreenPaint(std::vector<PaintRect>& paint, TextPainter& text, const Element& root,
                       std::string_view focusedId, const PoseSource& poseFor) {
    visitPreorder(root, [&](const Element& e, const Element*) {
        if (!e.visible) return;
        if (!e.focusable) {
            appendText(paint, text, e);
            return;
        }
        // Every focusable element animates: the outgoing target eases back
        // to neutral while the incoming one lifts (never only the focused one).
        const PosedBox posed = poseOf(e, focusedId, poseFor);
        const Rect shadow = intersect(posed.shadow, e.clip);
        const Rect r = intersect(posed.box, e.clip);
        if (r.w <= 0 || r.h <= 0) return;
        if (posed.hasShadow && shadow.w > 0 && shadow.h > 0)
            paint.push_back(PaintRect{shadow, theme::shadow()});
        paint.push_back(PaintRect{r, posed.focused ? theme::buttonFocused()
                                                   : (e.style.background ? *e.style.background
                                                                         : theme::button())});
        appendText(paint, text, e);
    });
}

// One text run as atlas quads: the pen walks the cached advances, so each
// glyph is one quad and no coverage is expanded per pixel. Returns false when a
// glyph cannot be drawn (the atlas refuses to fake one).
bool appendGlyphQuads(std::vector<GlyphQuad>& quads, const TextEngine& engine,
                      std::string_view text, int x, int y, Rect clip, Rgb color) {
    const TextMetrics m = engine.metrics();
    int penX = x;
    int baseline = y + m.ascent;
    for (char32_t codepoint : decodeUtf8(text)) {
        if (codepoint == U'\n') {
            penX = x;
            baseline += m.lineHeight;
            continue;
        }
        const GlyphCell* cell = engine.glyph(codepoint);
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
    rectangles_.clear();
    glyphs_.clear();
    textOk_ = true;
    textError_.clear();
}

void FramePainter::append(const Element& element, const PaintContext& context) {
    if (context.engine != nullptr && !context.engine->ready()) {
        textOk_ = false;
        if (textError_.empty()) textError_ = context.engine->error();
    }
    const PoseSource neutral = [](std::string_view) { return FocusPose{}; };
    const PoseSource& poseFor = context.pose != nullptr ? *context.pose : neutral;

    visitPreorder(element, [&](const Element& e, const Element*) {
        if (!e.visible) return;
        const Rect clip = intersect(e.clip, context.clip);
        if (clip.w <= 0 || clip.h <= 0) return;

        // The box a focused control is painted in; text rides on it so a lift
        // never leaves its label behind.
        Rect box = e.rect;
        if (e.focusable) {
            const PosedBox posed = poseOf(e, context.focusedId, poseFor);
            const Rect shadow = intersect(posed.shadow, clip);
            box = intersect(posed.box, clip);
            if (box.w <= 0 || box.h <= 0) return;
            if (posed.hasShadow && shadow.w > 0 && shadow.h > 0)
                rectangles_.push_back(PaintRect{shadow, theme::shadow()});
            rectangles_.push_back(
                PaintRect{box, posed.focused ? theme::buttonFocused()
                                            : (e.style.background ? *e.style.background
                                                                  : theme::button())});
        } else if (e.style.background) {
            const Rect fill = intersect(box, clip);
            if (fill.w <= 0 || fill.h <= 0) return;
            rectangles_.push_back(PaintRect{fill, *e.style.background});
        }
        if (e.text.empty()) return;
        const int x = box.x + kTextInset;
        const int y = box.y + kTextInset;
        if (context.engine == nullptr) {
            appendTextRects(rectangles_, e.text, x, y, clip, context.text);
            return;
        }
        if (!appendGlyphQuads(glyphs_, *context.engine, e.text, x, y, clip, context.text)) {
            textOk_ = false;
            if (textError_.empty()) textError_ = "glyph rasterization failed";
        }
    });
}

UiFrame FramePainter::finish() { return UiFrame{rectangles_, glyphs_}; }

} // namespace ui
