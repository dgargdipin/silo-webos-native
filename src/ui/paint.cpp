#include "ui/paint.hpp"

#include "ui/layout.hpp"

namespace ui {

std::vector<PaintCommand> buildPaintCommands(const Element& root) {
    std::vector<PaintCommand> commands;
    visitPreorder(root, [&](const Element& e, const Element*) {
        if (!e.visible || !e.style.background) return;
        const Rect r = intersect(e.rect, e.clip);
        if (r.w <= 0 || r.h <= 0) return;
        commands.push_back(PaintCommand{r, *e.style.background});
    });
    return commands;
}

} // namespace ui
