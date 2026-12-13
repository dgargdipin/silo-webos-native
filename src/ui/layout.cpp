#include "ui/layout.hpp"

#include <algorithm>

namespace ui {
namespace {

int clamped(int v) { return std::max(0, v); }

bool empty(Rect r) { return r.w <= 0 || r.h <= 0; }

Rect deflate(Rect r, Insets in) {
    // Excessive padding is split evenly across the axis (each side keeps
    // half of the available extent) so content never leaves the rect.
    int l = clamped(in.left), t = clamped(in.top);
    int rr = clamped(in.right), b = clamped(in.bottom);
    if (l + rr > r.w) { l = r.w / 2; rr = r.w - l; }
    if (t + b > r.h) { t = r.h / 2; b = r.h - t; }
    return Rect{r.x + l, r.y + t, clamped(r.w - l - rr), clamped(r.h - t - b)};
}

int mainExtent(const Rect& r, Flow flow) { return flow == Flow::Row ? r.w : r.h; }
int crossExtent(const Rect& r, Flow flow) { return flow == Flow::Row ? r.h : r.w; }

AxisSize& mainSize(Style& style, Flow flow) {
    return flow == Flow::Row ? style.width : style.height;
}
AxisSize& crossSize(Style& style, Flow flow) {
    return flow == Flow::Row ? style.height : style.width;
}

void layoutNode(Element& e, Rect rect, Rect inheritedClip, bool inheritedVisible);

void layoutChildren(Element& parent, Rect content, Rect childClip, bool visible) {
    const Flow flow = parent.style.flow;
    const int gap = clamped(parent.style.gap);
    const int mainAvail = clamped(mainExtent(content, flow));
    const int crossAvail = clamped(crossExtent(content, flow));
    const int count = (int)parent.children.size();
    const int gaps = count > 1 ? gap * (count - 1) : 0;

    int fixedTotal = 0, minTotal = 0, flexCount = 0;
    for (const Element& child : parent.children) {
        const AxisSize& ms = flow == Flow::Row ? child.style.width : child.style.height;
        if (ms.px) {
            fixedTotal += clamped(*ms.px);
        } else {
            ++flexCount;
            minTotal += clamped(ms.min);
        }
    }
    // Positive remainder only; a negative one leaves flexible children at
    // their minima (logical overflow is kept).
    const int remainder = mainAvail - fixedTotal - minTotal - gaps;
    const int share = flexCount > 0 && remainder > 0 ? remainder / flexCount : 0;
    int extra = flexCount > 0 && remainder > 0 ? remainder % flexCount : 0;

    int cursor = flow == Flow::Row ? content.x : content.y;
    for (Element& child : parent.children) {
        AxisSize& ms = mainSize(child.style, flow);
        int main = 0;
        if (ms.px) {
            main = clamped(*ms.px);
        } else {
            main = clamped(ms.min) + share + (extra > 0 ? 1 : 0);
            if (extra > 0) --extra;
        }
        AxisSize& cs = crossSize(child.style, flow);
        const int cross = cs.px ? clamped(*cs.px) : std::max(clamped(cs.min), crossAvail);
        const Rect r = flow == Flow::Row ? Rect{cursor, content.y, main, cross}
                                        : Rect{content.x, cursor, cross, main};
        layoutNode(child, r, childClip, visible);
        cursor += main + gap;
    }
}

void layoutNode(Element& e, Rect rect, Rect inheritedClip, bool inheritedVisible) {
    e.rect = rect;
    // An element is clipped by its ancestors, not by its own border box
    // (focus scale/lift must be allowed to paint outside its rect).
    e.clip = inheritedClip;
    e.visible = inheritedVisible && e.style.visible && !empty(intersect(e.rect, e.clip));
    const Rect content = deflate(rect, e.style.padding);
    const Rect childClip = e.style.clipChildren ? intersect(e.clip, content) : e.clip;
    layoutChildren(e, content, childClip, e.visible);
}

} // namespace

Rect intersect(Rect a, Rect b) {
    const int x = std::max(a.x, b.x);
    const int y = std::max(a.y, b.y);
    const int right = std::min(a.x + a.w, b.x + b.w);
    const int bottom = std::min(a.y + a.h, b.y + b.h);
    return Rect{x, y, std::max(0, right - x), std::max(0, bottom - y)};
}

void solveLayout(Element& root, LayoutConstraints constraints) {
    const Rect viewport{0, 0, clamped(constraints.width), clamped(constraints.height)};
    layoutNode(root, viewport, viewport, true);
}

} // namespace ui
