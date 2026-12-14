#include "ui/resume_prompt.hpp"

#include <cstdio>
#include <utility>

#include "ui/layout.hpp"
#include "ui/theme.hpp"

namespace ui {
namespace {

constexpr int kPanelWidth = 720;
constexpr int kPanelHeight = 360;
constexpr int kButtonHeight = 72;

Element label(std::string id, std::string text, int height) {
    Element e;
    e.type = ElementType::Label;
    e.id = std::move(id);
    e.text = std::move(text);
    e.style.height = AxisSize{height};
    return e;
}

Element answer(std::string id, std::string text) {
    Element e;
    e.type = ElementType::Button;
    e.id = std::move(id);
    e.text = std::move(text);
    e.focusable = true;
    e.style.height = AxisSize{kButtonHeight};
    return e;
}

} // namespace

std::string resumeTimestampLabel(std::int64_t positionNs) {
    if (positionNs < 0) positionNs = 0;
    const int64_t totalSeconds = positionNs / 1000000000LL;
    const int64_t hours = totalSeconds / 3600;
    const int64_t minutes = totalSeconds / 60 % 60;
    const int64_t seconds = totalSeconds % 60;
    char buf[32];
    if (hours > 0)
        std::snprintf(buf, sizeof buf, "%lld:%02lld:%02lld", (long long)hours, (long long)minutes,
                      (long long)seconds);
    else
        std::snprintf(buf, sizeof buf, "%lld:%02lld", (long long)minutes, (long long)seconds);
    return buf;
}

ResumePrompt::ResumePrompt(std::int64_t positionNs, media::IdentityStrength identityStrength,
                           FrameTime now)
    : positionNs_(positionNs < 0 ? kNoPosition : positionNs), identityStrength_(identityStrength) {
    build();
    animator_.reset(focus_.focusedId());
    (void)now;
}

void ResumePrompt::build() {
    root_ = Element{};
    root_.id = "resume-root";
    root_.style.flow = Flow::Column;
    // Full-canvas backdrop: the offer is decided before anything plays, so it
    // covers the plane instead of leaving the panel floating on black.
    root_.style.background = theme::kSurface;
    root_.style.padding = Insets{(theme::kCanvasWidth - kPanelWidth) / 2,
                                 (theme::kCanvasHeight - kPanelHeight) / 2,
                                 (theme::kCanvasWidth - kPanelWidth) / 2,
                                 (theme::kCanvasHeight - kPanelHeight) / 2};

    Element panel;
    panel.id = "resume-panel";
    panel.style.flow = Flow::Column;
    panel.style.width = AxisSize{kPanelWidth};
    panel.style.height = AxisSize{kPanelHeight};
    panel.style.gap = theme::kSpaceSm;
    panel.style.background = theme::kSurfaceRaised;
    panel.style.padding = Insets{theme::kSpaceLg, theme::kSpaceLg, theme::kSpaceLg, theme::kSpaceLg};
    panel.children.push_back(label(std::string(kTitleId), "Continue watching", 48));
    // The answer says what the offer is worth: a weak identity names the
    // position it remembers and admits the link was not verified.
    std::string resume = "Resume from " + resumeTimestampLabel(positionNs_);
    if (identityStrength_ != media::IdentityStrength::Verified)
        resume += std::string(kUnverifiedSuffix);
    panel.children.push_back(answer(std::string(kResumeId), std::move(resume)));
    panel.children.push_back(answer(std::string(kStartOverId), "Start over"));
    panel.children.push_back(answer(std::string(kCancelId), "Cancel"));
    root_.children.push_back(std::move(panel));

    graph_ = FocusGraph{};
    graph_.landingOrder = {std::string(kResumeId), std::string(kStartOverId),
                           std::string(kCancelId)};
    graph_.neighbors[std::string(kResumeId)].down = std::string(kStartOverId);
    graph_.neighbors[std::string(kStartOverId)].up = std::string(kResumeId);
    graph_.neighbors[std::string(kStartOverId)].down = std::string(kCancelId);
    graph_.neighbors[std::string(kCancelId)].up = std::string(kStartOverId);
    solveLayout(root_, LayoutConstraints{theme::kCanvasWidth, theme::kCanvasHeight});
    focus_.reconcile(root_, graph_);
}

ResumePrompt::Choice ResumePrompt::handleKey(RemoteKey key, FrameTime now) {
    switch (key) {
        case RemoteKey::Up:
            if (focus_.move(root_, graph_, Direction::Up)) animator_.retarget(focus_.focusedId(), now);
            return Choice::None;
        case RemoteKey::Down:
            if (focus_.move(root_, graph_, Direction::Down))
                animator_.retarget(focus_.focusedId(), now);
            return Choice::None;
        case RemoteKey::Enter:
            if (focus_.focusedId() == kResumeId) return Choice::Resume;
            if (focus_.focusedId() == kStartOverId) return Choice::StartOver;
            return Choice::Cancel;
        case RemoteKey::Back:
        case RemoteKey::LongPress:
            return Choice::Cancel;
        default:
            return Choice::None;
    }
}

} // namespace ui
