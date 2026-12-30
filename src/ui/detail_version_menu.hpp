#pragma once

#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>

#include "media/play_intent.hpp"
#include "ui/element.hpp"
#include "ui/focus.hpp"
#include "ui/input.hpp"
#include "ui/layout.hpp"
#include "ui/theme.hpp"

namespace ui {

// Apple TV-style frosted long-press menu for Detail version rows when a title
// already has a saved resume position: Resume from checkpoint (default) or Play
// from beginning.
class DetailVersionMenu {
public:
    static constexpr std::string_view kRootId = "ver-menu-root";
    static constexpr std::string_view kPanelId = "ver-menu-panel";
    static constexpr std::string_view kTitleId = "ver-menu-title";
    static constexpr std::string_view kSubtitleId = "ver-menu-subtitle";
    static constexpr std::string_view kResumeId = "ver-menu-resume";
    static constexpr std::string_view kStartOverId = "ver-menu-start-over";

    enum class Choice { None, Resume, StartOver, Cancel };

    DetailVersionMenu(std::string versionId, std::string title, std::int64_t resumePositionNs,
                      media::PlayIntent resumeIntent, FrameTime now)
        : versionId_(std::move(versionId)),
          title_(title.empty() ? "Selected Version" : std::move(title)),
          resumePositionNs_(resumePositionNs),
          resumeIntent_(resumeIntent) {
        build();
        animator_.reset(focus_.focusedId());
        (void)now;
    }

    const std::string& versionId() const { return versionId_; }
    const std::string& title() const { return title_; }
    std::int64_t resumePositionNs() const { return resumePositionNs_; }
    media::PlayIntent resumeIntent() const { return resumeIntent_; }
    const Element& root() const { return root_; }
    const FocusGraph& graph() const { return graph_; }
    const std::string& focusedId() const { return focus_.focusedId(); }
    FocusPose pose(std::string_view id, FrameTime now) const { return animator_.pose(id, now); }

    Choice handleKey(RemoteKey key, FrameTime now) {
        switch (key) {
            case RemoteKey::Up:
                if (focus_.move(root_, graph_, Direction::Up))
                    animator_.retarget(focus_.focusedId(), now);
                return Choice::None;
            case RemoteKey::Down:
                if (focus_.move(root_, graph_, Direction::Down))
                    animator_.retarget(focus_.focusedId(), now);
                return Choice::None;
            case RemoteKey::Back:
            case RemoteKey::LongPress:
                return Choice::Cancel;
            case RemoteKey::Enter:
                if (focus_.focusedId() == kResumeId) return Choice::Resume;
                if (focus_.focusedId() == kStartOverId) return Choice::StartOver;
                return Choice::Cancel;
            default:
                return Choice::None;
        }
    }

private:
    static std::string hmsLabel(std::int64_t positionNs) {
        const std::int64_t seconds = positionNs > 0 ? positionNs / 1'000'000'000LL : 0;
        char text[32];
        std::snprintf(text, sizeof text, "%lld:%02lld:%02lld",
                      static_cast<long long>(seconds / 3600),
                      static_cast<long long>((seconds % 3600) / 60),
                      static_cast<long long>(seconds % 60));
        return text;
    }

    static Element label(std::string id, std::string text, int basePx, TextRole role,
                         FontWeight weight, Rgb color, int boxPx, bool wrap = false,
                         int maxLines = 1) {
        Element e;
        e.type = ElementType::Label;
        e.id = std::move(id);
        e.text = std::move(text);
        e.style.height = AxisSize{theme::typeScale(boxPx)};
        e.style.text = theme::weightedStyle(role, weight, basePx, wrap, maxLines);
        e.style.text.color = color;
        return e;
    }

    static Element rowButton(std::string id, std::string text, IconKind icon) {
        Element e;
        e.type = ElementType::Button;
        e.id = std::move(id);
        e.text = std::move(text);
        e.focusable = true;
        e.style.radius = 14;
        e.style.icon = icon;
        e.style.iconSize = 22;
        e.style.background = Rgb{30, 34, 46};
        e.style.opacity = 225;
        e.style.borderColor = Rgb{255, 255, 255};
        e.style.borderAlpha = 28;
        e.style.borderWidth = 1;
        e.style.height = AxisSize{64};
        e.style.text = theme::weightedStyle(TextRole::Control, FontWeight::SemiBold, 23);
        return e;
    }

    void build() {
        constexpr int kPanelWidth = 760;
        constexpr int kPanelHeight = 352;

        root_ = Element{};
        root_.id = std::string(kRootId);
        root_.style.flow = Flow::Column;
        root_.style.background = Rgb{6, 8, 12};
        root_.style.opacity = 185;
        root_.style.padding = Insets{(theme::kCanvasWidth - kPanelWidth) / 2,
                                     (theme::kCanvasHeight - kPanelHeight) / 2,
                                     (theme::kCanvasWidth - kPanelWidth) / 2,
                                     (theme::kCanvasHeight - kPanelHeight) / 2};

        Element panel;
        panel.id = std::string(kPanelId);
        panel.style.flow = Flow::Column;
        panel.style.width = AxisSize{kPanelWidth};
        panel.style.height = AxisSize{kPanelHeight};
        panel.style.gap = 12;
        panel.style.decoration = Decoration::Panel;
        panel.style.background = Rgb{20, 23, 32};
        panel.style.opacity = 246;
        panel.style.radius = 28;
        panel.style.borderColor = Rgb{255, 255, 255};
        panel.style.borderAlpha = 42;
        panel.style.borderWidth = 1;
        panel.style.padding = Insets{32, 30, 32, 30};

        panel.children.push_back(label(std::string(kTitleId), title_, 24, TextRole::Heading,
                                       FontWeight::Bold, theme::kTextPrimary, 66, true, 2));
        panel.children.push_back(label(std::string(kSubtitleId), "Playback Options", 18,
                                       TextRole::Caption, FontWeight::Medium,
                                       Rgb{166, 174, 190}, 26));

        graph_ = FocusGraph{};
        panel.children.push_back(rowButton(std::string(kResumeId),
                                           "Resume " + hmsLabel(resumePositionNs_),
                                           IconKind::Play));
        graph_.landingOrder.push_back(std::string(kResumeId));

        panel.children.push_back(
            rowButton(std::string(kStartOverId), "Play from beginning", IconKind::Restart));
        graph_.landingOrder.push_back(std::string(kStartOverId));

        graph_.neighbors[std::string(kResumeId)].down = std::string(kStartOverId);
        graph_.neighbors[std::string(kStartOverId)].up = std::string(kResumeId);

        root_.children.push_back(std::move(panel));
        solveLayout(root_, LayoutConstraints{theme::kCanvasWidth, theme::kCanvasHeight});
        focus_.restore(root_, graph_, std::string(kResumeId));
    }

    std::string versionId_;
    std::string title_;
    std::int64_t resumePositionNs_ = 0;
    media::PlayIntent resumeIntent_ = media::PlayIntent::StartAtChapter;
    Element root_;
    FocusGraph graph_;
    FocusController focus_;
    FocusAnimator animator_;
};

} // namespace ui
