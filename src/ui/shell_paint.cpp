#include "ui/shell_paint.hpp"

#include <algorithm>
#include <cmath>

#include "ui/layout.hpp"

namespace ui {
namespace {

constexpr Rgb kFocusedButton{0x31, 0x54, 0x71};
constexpr Rgb kButton{0x24, 0x40, 0x5A};
constexpr Rgb kShadow{0x0A, 0x14, 0x1E};

} // namespace

std::vector<PaintRect> buildShellPaint(const Shell& shell, FrameTime now, Rgb clear) {
    std::vector<PaintRect> paint;
    paint.push_back(PaintRect{Rect{0, 0, 1920, 1080}, clear});
    visitPreorder(shell.root(), [&](const Element& e, const Element*) {
        if (!e.visible || !e.focusable) return;
        const bool focused = e.id == shell.focusedId();
        // Every focusable element animates: the outgoing target eases back
        // to neutral while the incoming one lifts (never only the focused one).
        const FocusPose pose = shell.pose(e.id, now);
        Rect r = e.rect;
        const int cx = r.x + r.w / 2;
        const int cy = r.y + r.h / 2;
        r.w = (int)std::lround(r.w * pose.scale);
        r.h = (int)std::lround(r.h * pose.scale);
        r.x = cx - r.w / 2;
        r.y = cy - r.h / 2 - (int)std::lround(pose.liftPx);
        const int shadow = (int)std::lround(pose.shadowOffsetPx);
        Rect shadowRect = intersect(Rect{r.x, r.y + shadow, r.w, r.h}, e.clip);
        r = intersect(r, e.clip);
        if (r.w <= 0 || r.h <= 0) return;
        if (shadow > 0 && shadowRect.w > 0 && shadowRect.h > 0)
            paint.push_back(PaintRect{shadowRect, kShadow});
        paint.push_back(PaintRect{r, focused ? kFocusedButton : kButton});
    });
    return paint;
}

} // namespace ui
