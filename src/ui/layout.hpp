#pragma once

#include "ui/element.hpp"

namespace ui {

struct LayoutConstraints {
    int width = 1920;
    int height = 1080;
};

// Intersection of two rects; an empty rect (w or h <= 0) when disjoint.
Rect intersect(Rect a, Rect b);

// Deterministic integer layout over the retained tree. The root fills the
// constraint viewport; each node lays out its children along its flow with
// padding and gaps, distributing positive remainder equally among flexible
// children (earlier children get remainder pixels). Logical rects are kept
// on overflow; clip is narrowed to a parent's content rect when that
// parent has clipChildren, and effective visible = ancestor visibility &&
// local visibility && nonempty(rect ∩ clip).
void solveLayout(Element& root, LayoutConstraints constraints);

} // namespace ui
