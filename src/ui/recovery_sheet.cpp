#include "ui/recovery_sheet.hpp"

#include <utility>

#include "ui/layout.hpp"
#include "ui/theme.hpp"

namespace ui {
namespace {

constexpr int kPanelWidth = 820;
constexpr int kPanelHeight = 460;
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
    e.style.centered = true;
    e.style.decoration = Decoration::Glass;
    e.style.focusStyle = FocusStyle::LuminousGlass;
    e.style.radius = kButtonHeight / 2;
    e.style.background = Rgb{255, 255, 255};
    e.style.opacity = 0;
    e.style.borderAlpha = 0;
    e.style.height = AxisSize{kButtonHeight};
    e.style.text = theme::weightedStyle(TextRole::Control, FontWeight::SemiBold, 23);
    return e;
}

} // namespace

RecoverySheet::RecoverySheet(std::string title, std::string reason, std::string reasonCode,
                             FrameTime now)
    : RecoverySheet(std::move(title), std::move(reason), std::move(reasonCode), now, Actions{}) {}

RecoverySheet::RecoverySheet(std::string title, std::string reason, std::string reasonCode,
                             FrameTime now, Actions actions)
    : title_(std::move(title)), reason_(std::move(reason)), reasonCode_(std::move(reasonCode)),
      actions_(actions) {
    build();
    animator_.reset(focus_.focusedId());
    (void)now;
}

void RecoverySheet::build() {
    root_ = Element{};
    root_.id = std::string(kRootId);
    root_.style.flow = Flow::Column;
    root_.style.decoration = Decoration::Hero;
    root_.style.padding = Insets{(theme::kCanvasWidth - kPanelWidth) / 2,
                                 (theme::kCanvasHeight - kPanelHeight) / 2,
                                 (theme::kCanvasWidth - kPanelWidth) / 2,
                                 (theme::kCanvasHeight - kPanelHeight) / 2};

    Element panel;
    panel.id = "recovery-panel";
    panel.style.flow = Flow::Column;
    panel.style.width = AxisSize{kPanelWidth};
    panel.style.height = AxisSize{kPanelHeight};
    panel.style.gap = theme::kSpaceSm;
    panel.style.padding =
        Insets{theme::kSpaceXl, theme::kSpaceXl, theme::kSpaceXl, theme::kSpaceXl};
    panel.style.decoration = Decoration::Glass;
    panel.style.background = Rgb{28, 30, 38};
    panel.style.opacity = 224;
    panel.style.radius = 36;
    panel.children.push_back(label(std::string(kTitleId), title_, 38, TextRole::Heading, true, 2, 50));
    Element reasonLabel = label(std::string(kReasonId), reason_, 26, TextRole::Body, true, 3, 110);
    reasonLabel.style.text.color = Rgb{208, 214, 226};
    panel.children.push_back(std::move(reasonLabel));
    Element codeLabel = label(std::string(kReasonCodeId), reasonCode_, 18, TextRole::Caption);
    codeLabel.style.text.hidden = true; // keep internal reason code in debug projection only
    panel.children.push_back(std::move(codeLabel));
    if (actions_.retry) panel.children.push_back(button(std::string(kRetryId), "Retry"));
    if (actions_.versions) panel.children.push_back(button(std::string(kVersionsId), "Versions"));
    if (actions_.back) panel.children.push_back(button(std::string(kBackId), "Back"));
    root_.children.push_back(std::move(panel));

    graph_ = FocusGraph{};
    if (actions_.retry) graph_.landingOrder.push_back(std::string(kRetryId));
    if (actions_.versions) graph_.landingOrder.push_back(std::string(kVersionsId));
    if (actions_.back) graph_.landingOrder.push_back(std::string(kBackId));
    for (std::size_t i = 0; i < graph_.landingOrder.size(); ++i) {
        if (i > 0) graph_.neighbors[graph_.landingOrder[i]].up = graph_.landingOrder[i - 1];
        if (i + 1 < graph_.landingOrder.size())
            graph_.neighbors[graph_.landingOrder[i]].down = graph_.landingOrder[i + 1];
    }
    solveLayout(root_, LayoutConstraints{theme::kCanvasWidth, theme::kCanvasHeight});
    focus_.restore(root_, graph_, graph_.landingOrder.empty() ? std::string()
                                                              : graph_.landingOrder.front());
}

RecoverySheet::Choice RecoverySheet::handleKey(RemoteKey key, FrameTime now) {
    switch (key) {
        case RemoteKey::Up:
            if (focus_.move(root_, graph_, Direction::Up)) animator_.retarget(focus_.focusedId(), now);
            return Choice::None;
        case RemoteKey::Down:
            if (focus_.move(root_, graph_, Direction::Down))
                animator_.retarget(focus_.focusedId(), now);
            return Choice::None;
        case RemoteKey::Enter:
            if (focus_.focusedId() == kRetryId) return Choice::Retry;
            if (focus_.focusedId() == kVersionsId) return Choice::Versions;
            return Choice::Back;
        case RemoteKey::Back:
        case RemoteKey::LongPress:
            return Choice::Back;
        default:
            return Choice::None;
    }
}

} // namespace ui
