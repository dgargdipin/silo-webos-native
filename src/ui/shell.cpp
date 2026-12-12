#include "ui/shell.hpp"

#include "ui/layout.hpp"

namespace ui {
namespace {

Element makeLabel(std::string id, std::string text, int height) {
    Element e;
    e.type = ElementType::Label;
    e.id = std::move(id);
    e.text = std::move(text);
    e.style.height = AxisSize{height};
    return e;
}

Element makeButton(std::string id, std::string text) {
    Element e;
    e.type = ElementType::Button;
    e.id = std::move(id);
    e.text = std::move(text);
    e.focusable = true;
    e.style.width = AxisSize{192};
    e.style.height = AxisSize{72};
    return e;
}

Element makeRow(std::string id) {
    Element e;
    e.id = std::move(id);
    e.style.flow = Flow::Row;
    e.style.height = AxisSize{72};
    e.style.gap = 24;
    return e;
}

} // namespace

Shell::Shell(FrameTime now) {
    root_.id = "shell-root";
    root_.style.flow = Flow::Column;
    root_.style.padding = Insets{88, 88, 88, 0};
    root_.style.gap = 24;

    root_.children.push_back(makeLabel("shell-title", "Silo", 32));

    Element rowA = makeRow("shell-row-a");
    rowA.children.push_back(makeButton("shell-one", "One"));
    rowA.children.push_back(makeButton("shell-two", "Two"));
    root_.children.push_back(std::move(rowA));

    Element rowB = makeRow("shell-row-b");
    rowB.children.push_back(makeButton("shell-three", "Three"));
    root_.children.push_back(std::move(rowB));

    root_.children.push_back(makeLabel("shell-status", "", 32));

    solveLayout(root_, LayoutConstraints{1920, 1080});

    graph_.landingOrder = {"shell-one", "shell-two", "shell-three"};
    graph_.neighbors["shell-one"] = Neighbors{"", "shell-three", "", "shell-two"};
    graph_.neighbors["shell-two"] = Neighbors{"", "", "shell-one", ""};
    graph_.neighbors["shell-three"] = Neighbors{"shell-one", "", "", ""};

    focus_.reconcile(root_, graph_);
    animator_.retarget(focus_.focusedId(), now);
}

std::string Shell::focusedLabel() const {
    const Element* e = findElement(root_, focus_.focusedId());
    return e ? e->text : std::string();
}

void Shell::setStatus(const std::string& text) {
    if (Element* status = findElement(root_, "shell-status")) status->text = text;
}

bool Shell::handleKey(RemoteKey key, FrameTime now) {
    switch (key) {
        case RemoteKey::Up:
        case RemoteKey::Down:
        case RemoteKey::Left:
        case RemoteKey::Right: {
            const Direction dir = key == RemoteKey::Up     ? Direction::Up
                                  : key == RemoteKey::Down ? Direction::Down
                                  : key == RemoteKey::Left ? Direction::Left
                                                           : Direction::Right;
            const bool moved = focus_.move(root_, graph_, dir);
            if (moved) animator_.retarget(focus_.focusedId(), now);
            return moved;
        }
        case RemoteKey::Enter:
            setStatus("Enter " + focusedLabel());
            return true;
        case RemoteKey::LongPress:
            setStatus("Held " + focusedLabel());
            return true;
        case RemoteKey::Back:
            setStatus("Back");
            focus_.restore(root_, graph_, "shell-one");
            animator_.retarget(focus_.focusedId(), now);
            return true;
    }
    return false;
}

} // namespace ui
