#include "ui/resume_prompt.hpp"

#include <cstdio>
#include <utility>

#include "ui/layout.hpp"
#include "ui/theme.hpp"

namespace ui {
namespace {

constexpr int kPanelWidth = 860;
constexpr int kPanelHeight = 420;
// The audio answer is one more row: the panel grows instead of squeezing it.
constexpr int kPanelHeightWithAudio = 496;
constexpr int kButtonHeight = 80;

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

Element answer(std::string id, std::string text) {
    Element e;
    e.type = ElementType::Button;
    e.id = std::move(id);
    e.text = std::move(text);
    e.focusable = true;
    e.style.decoration = Decoration::Glass;
    e.style.focusStyle = FocusStyle::LuminousGlass;
    e.style.radius = 32;
    e.style.background = Rgb{255, 255, 255};
    e.style.opacity = 0;
    e.style.borderAlpha = 0;
    e.style.height = AxisSize{kButtonHeight};
    // Wrap so unverified-link warnings stay fully readable in Large text (F043).
    e.style.text = theme::weightedStyle(TextRole::Control, FontWeight::SemiBold, 23, true, 2);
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
                           FrameTime now, std::string audioLabel)
    : positionNs_(positionNs < 0 ? kNoPosition : positionNs),
      identityStrength_(identityStrength),
      audioLabel_(std::move(audioLabel)) {
    build();
    animator_.reset(focus_.focusedId());
    (void)now;
}

void ResumePrompt::build() {
    const int panelHeight = audioLabel_.empty() ? kPanelHeight : kPanelHeightWithAudio;
    root_ = Element{};
    root_.id = "resume-root";
    root_.style.flow = Flow::Column;
    root_.style.decoration = Decoration::Hero;
    root_.style.padding = Insets{(theme::kCanvasWidth - kPanelWidth) / 2,
                                 (theme::kCanvasHeight - panelHeight) / 2,
                                 (theme::kCanvasWidth - kPanelWidth) / 2,
                                 (theme::kCanvasHeight - panelHeight) / 2};

    Element panel;
    panel.id = "resume-panel";
    panel.style.flow = Flow::Column;
    panel.style.width = AxisSize{kPanelWidth};
    panel.style.height = AxisSize{panelHeight};
    panel.style.gap = theme::kSpaceSm;
    panel.style.decoration = Decoration::Glass;
    panel.style.background = Rgb{28, 30, 38};
    panel.style.opacity = 224;
    panel.style.radius = 36;
    panel.style.padding = Insets{theme::kSpaceXl, theme::kSpaceXl, theme::kSpaceXl, theme::kSpaceXl};
    panel.children.push_back(label(std::string(kTitleId), "Continue watching", 38, TextRole::Heading, false, 1, 48));
    // The answer says what the offer is worth: a weak identity names the
    // position it remembers and admits the link was not verified.
    std::string resume = "Resume from " + resumeTimestampLabel(positionNs_);
    if (identityStrength_ != media::IdentityStrength::Verified)
        resume += std::string(kUnverifiedSuffix);
    panel.children.push_back(answer(std::string(kResumeId), std::move(resume)));
    panel.children.push_back(answer(std::string(kStartOverId), "Start over"));
    if (!audioLabel_.empty())
        panel.children.push_back(answer(std::string(kAudioId), audioLabel_));
    panel.children.push_back(answer(std::string(kCancelId), "Cancel"));
    root_.children.push_back(std::move(panel));

    graph_ = FocusGraph{};
    graph_.landingOrder = {std::string(kResumeId), std::string(kStartOverId)};
    if (!audioLabel_.empty()) graph_.landingOrder.push_back(std::string(kAudioId));
    graph_.landingOrder.push_back(std::string(kCancelId));
    for (std::size_t i = 0; i < graph_.landingOrder.size(); ++i) {
        if (i > 0) graph_.neighbors[graph_.landingOrder[i]].up = graph_.landingOrder[i - 1];
        if (i + 1 < graph_.landingOrder.size())
            graph_.neighbors[graph_.landingOrder[i]].down = graph_.landingOrder[i + 1];
    }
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
            if (focus_.focusedId() == kAudioId) return Choice::ChooseAudio;
            return Choice::Cancel;
        case RemoteKey::Back:
        case RemoteKey::LongPress:
            return Choice::Cancel;
        default:
            return Choice::None;
    }
}

} // namespace ui
