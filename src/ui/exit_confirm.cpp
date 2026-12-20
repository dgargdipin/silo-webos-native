#include "ui/exit_confirm.hpp"

#include <utility>

#include "ui/layout.hpp"
#include "ui/theme.hpp"

namespace ui {
namespace {

constexpr int kPanelWidth = 760;
constexpr int kPanelHeight = 360;
constexpr int kButtonHeight = 68;

Element label(std::string id, std::string text, int basePx, TextRole role = TextRole::Body,
              bool wrap = false, int maxLines = 1, int boxBase = 0) {
    Element e;
    e.type = ElementType::Label;
    e.id = std::move(id);
    e.text = std::move(text);
    const int box = boxBase > 0 ? boxBase : basePx;
    e.style.height = AxisSize{theme::typeScale(box)};
    e.style.text = theme::roleStyle(role, basePx, wrap, maxLines);
    return e;
}

Element button(std::string id, std::string text) {
    Element e;
    e.type = ElementType::Button;
    e.id = std::move(id);
    e.text = std::move(text);
    e.focusable = true;
    e.style.radius = 14;
    e.style.background = Rgb{30, 34, 46};
    e.style.height = AxisSize{kButtonHeight};
    e.style.text = theme::weightedStyle(TextRole::Control, FontWeight::SemiBold, 24);
    return e;
}

} // namespace

ExitConfirm::ExitConfirm(FrameTime now) {
    build();
    animator_.reset(focus_.focusedId());
    (void)now;
}

void ExitConfirm::build() {
    root_ = Element{};
    root_.id = std::string(kRootId);
    root_.style.flow = Flow::Column;
    root_.style.background = theme::kSurface;
    root_.style.padding = Insets{(theme::kCanvasWidth - kPanelWidth) / 2,
                                 (theme::kCanvasHeight - kPanelHeight) / 2,
                                 (theme::kCanvasWidth - kPanelWidth) / 2,
                                 (theme::kCanvasHeight - kPanelHeight) / 2};

    Element panel;
    panel.id = std::string(kPanelId);
    panel.style.flow = Flow::Column;
    panel.style.width = AxisSize{kPanelWidth};
    panel.style.height = AxisSize{kPanelHeight};
    panel.style.gap = theme::kSpaceSm;
    panel.style.decoration = Decoration::Panel;
    panel.style.background = Rgb{20, 22, 30};
    panel.style.radius = 28;
    panel.style.padding = Insets{theme::kSpaceXl, theme::kSpaceXl, theme::kSpaceXl, theme::kSpaceXl};
    panel.children.push_back(label(std::string(kTitleId), "Exit Silo?", 38, TextRole::Heading, false, 1, 52));
    Element body = label(std::string(kBodyId), "Do you want to close the app?", 24, TextRole::Body, false, 1, 32);
    body.style.text.color = theme::textMuted();
    panel.children.push_back(std::move(body));
    panel.children.push_back(button(std::string(kCancelId), "Cancel"));
    panel.children.push_back(button(std::string(kConfirmId), "Exit"));
    root_.children.push_back(std::move(panel));

    graph_ = FocusGraph{};
    graph_.landingOrder = {std::string(kCancelId), std::string(kConfirmId)};
    graph_.neighbors[std::string(kCancelId)].down = std::string(kConfirmId);
    graph_.neighbors[std::string(kCancelId)].right = std::string(kConfirmId);
    graph_.neighbors[std::string(kConfirmId)].up = std::string(kCancelId);
    graph_.neighbors[std::string(kConfirmId)].left = std::string(kCancelId);
    solveLayout(root_, LayoutConstraints{theme::kCanvasWidth, theme::kCanvasHeight});
    focus_.restore(root_, graph_, std::string(kCancelId));
}

ExitConfirm::Choice ExitConfirm::handleKey(RemoteKey key, FrameTime now) {
    switch (key) {
        case RemoteKey::Up:
            if (focus_.move(root_, graph_, Direction::Up))
                animator_.retarget(focus_.focusedId(), now);
            return Choice::None;
        case RemoteKey::Down:
            if (focus_.move(root_, graph_, Direction::Down))
                animator_.retarget(focus_.focusedId(), now);
            return Choice::None;
        case RemoteKey::Left:
            if (focus_.move(root_, graph_, Direction::Left))
                animator_.retarget(focus_.focusedId(), now);
            return Choice::None;
        case RemoteKey::Right:
            if (focus_.move(root_, graph_, Direction::Right))
                animator_.retarget(focus_.focusedId(), now);
            return Choice::None;
        case RemoteKey::Enter:
            return focus_.focusedId() == std::string(kConfirmId) ? Choice::Confirm
                                                                 : Choice::Cancel;
        case RemoteKey::Back:
        case RemoteKey::LongPress:
            return Choice::Cancel;
        default:
            return Choice::None;
    }
}

} // namespace ui
