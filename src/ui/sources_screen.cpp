#include "ui/sources_screen.hpp"

#include "ui/layout.hpp"

namespace ui {
namespace {

Element label(std::string id, std::string text, int height) {
    Element e;
    e.type = ElementType::Label;
    e.id = std::move(id);
    e.text = std::move(text);
    e.style.height = AxisSize{height};
    return e;
}

} // namespace

SourcesScreen::SourcesScreen(media::SourcesModel& model, FrameTime now) : model_(model) {
    (void)now;
    build();
    focus_.reconcile(root_, graph_);
    animator_.reset(focus_.focusedId());
}

void SourcesScreen::build() {
    const std::string keep = focus_.focusedId();

    root_ = Element{};
    root_.id = "sources-root";
    root_.style.flow = Flow::Column;
    root_.style.padding = Insets{88, 88, 88, 0};
    root_.style.gap = 24;
    root_.children.push_back(label("sources-title", "Sources", 48));

    Element list;
    list.id = "sources-list";
    list.style.flow = Flow::Column;
    list.style.gap = 8;

    graph_ = FocusGraph{};
    const auto& sources = model_.sources();
    for (std::size_t i = 0; i < sources.size(); ++i) {
        const std::string id = "source-" + std::to_string(i);
        Element row;
        row.type = ElementType::Button;
        row.id = id;
        row.text = sources[i].uri;
        row.focusable = true;
        row.style.height = AxisSize{72};
        list.children.push_back(std::move(row));
        graph_.landingOrder.push_back(id);
    }
    if (sources.empty()) {
        Element empty;
        empty.type = ElementType::Label;
        empty.id = "sources-empty";
        empty.text = "No sources. Add a file or URL.";
        empty.style.height = AxisSize{48};
        list.children.push_back(std::move(empty));
    }
    root_.children.push_back(std::move(list));
    root_.children.push_back(label("sources-status", status_, 32));

    // Chain up/down through the rows.
    for (std::size_t i = 0; i < graph_.landingOrder.size(); ++i) {
        Neighbors n;
        if (i > 0) n.up = graph_.landingOrder[i - 1];
        if (i + 1 < graph_.landingOrder.size()) n.down = graph_.landingOrder[i + 1];
        graph_.neighbors[graph_.landingOrder[i]] = n;
    }
    solveLayout(root_, LayoutConstraints{1920, 1080});
    (void)keep;
}

void SourcesScreen::setStatus(const std::string& text) {
    status_ = text;
    if (Element* e = findElement(root_, "sources-status")) e->text = status_;
}

int SourcesScreen::focusedIndex() const {
    const std::string& id = focus_.focusedId();
    const std::string prefix = "source-";
    if (id.rfind(prefix, 0) != 0) return -1;
    try {
        return std::stoi(id.substr(prefix.size()));
    } catch (const std::exception&) {
        return -1;
    }
}

void SourcesScreen::refresh(FrameTime now) {
    (void)now;
    build();
    focus_.reconcile(root_, graph_);
    animator_.reset(focus_.focusedId());
    model_.select(focusedIndex());
}

SourcesScreen::Action SourcesScreen::handleKey(RemoteKey key, FrameTime now) {
    switch (key) {
        case RemoteKey::Up:
        case RemoteKey::Down: {
            const bool moved = focus_.move(root_, graph_, key == RemoteKey::Up ? Direction::Up
                                                                              : Direction::Down);
            if (moved) {
                animator_.retarget(focus_.focusedId(), now);
                model_.select(focusedIndex());
            }
            return Action::None;
        }
        case RemoteKey::Enter:
            return focusedIndex() >= 0 ? Action::OpenSelected : Action::None;
        case RemoteKey::Back:
            return Action::Back;
        default:
            return Action::None;
    }
}

} // namespace ui
