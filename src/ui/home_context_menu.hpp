#pragma once

#include <string>
#include <string_view>

#include "ui/element.hpp"
#include "ui/focus.hpp"
#include "ui/input.hpp"
#include "ui/layout.hpp"
#include "ui/theme.hpp"

namespace ui {

// Apple TV-style frosted long-press context menu for Home / Continue Watching
// cards: Mark as Watched, Dismiss, Details.
class HomeContextMenu {
public:
    static constexpr std::string_view kRootId = "cw-menu-root";
    static constexpr std::string_view kPanelId = "cw-menu-panel";
    static constexpr std::string_view kTitleId = "cw-menu-title";
    static constexpr std::string_view kSubtitleId = "cw-menu-subtitle";
    static constexpr std::string_view kWatchedId = "cw-menu-watched";
    static constexpr std::string_view kDismissId = "cw-menu-dismiss";
    static constexpr std::string_view kDetailsId = "cw-menu-details";

    enum class Choice { None, MarkWatched, Dismiss, Details, Cancel };

    HomeContextMenu(std::string itemId, std::string title, bool continueWatching, FrameTime now)
        : itemId_(std::move(itemId)),
          title_(title.empty() ? "Title" : std::move(title)),
          continueWatching_(continueWatching) {
        build();
        animator_.reset(focus_.focusedId());
        (void)now;
    }

    const std::string& itemId() const { return itemId_; }
    const std::string& title() const { return title_; }
    bool continueWatching() const { return continueWatching_; }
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
                return Choice::Cancel;
            case RemoteKey::Enter:
                if (focus_.focusedId() == kWatchedId) return Choice::MarkWatched;
                if (focus_.focusedId() == kDismissId) return Choice::Dismiss;
                if (focus_.focusedId() == kDetailsId) return Choice::Details;
                return Choice::Cancel;
            default:
                return Choice::None;
        }
    }

private:
    static Element label(std::string id, std::string text, int basePx, TextRole role,
                         FontWeight weight, Rgb color, int boxPx) {
        Element e;
        e.type = ElementType::Label;
        e.id = std::move(id);
        e.text = std::move(text);
        e.style.height = AxisSize{theme::typeScale(boxPx)};
        e.style.text = theme::weightedStyle(role, weight, basePx, false, 1);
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
        constexpr int kPanelWidth = 640;
        const int kPanelHeight = continueWatching_ ? 404 : 330;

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

        panel.children.push_back(label(std::string(kTitleId), title_, 32, TextRole::Heading,
                                       FontWeight::Bold, theme::kTextPrimary, 42));
        panel.children.push_back(label(std::string(kSubtitleId),
                                       continueWatching_ ? "Continue Watching" : "Options", 18,
                                       TextRole::Caption, FontWeight::Medium,
                                       Rgb{166, 174, 190}, 26));

        graph_ = FocusGraph{};
        panel.children.push_back(
            rowButton(std::string(kWatchedId), "Mark as Watched", IconKind::Check));
        graph_.landingOrder.push_back(std::string(kWatchedId));
        if (continueWatching_) {
            panel.children.push_back(
                rowButton(std::string(kDismissId), "Dismiss", IconKind::Clear));
            graph_.landingOrder.push_back(std::string(kDismissId));
        }
        panel.children.push_back(
            rowButton(std::string(kDetailsId), "Details", IconKind::ChevronRight));
        graph_.landingOrder.push_back(std::string(kDetailsId));

        for (std::size_t i = 0; i < graph_.landingOrder.size(); ++i) {
            const std::string& id = graph_.landingOrder[i];
            if (i > 0) graph_.neighbors[id].up = graph_.landingOrder[i - 1];
            if (i + 1 < graph_.landingOrder.size())
                graph_.neighbors[id].down = graph_.landingOrder[i + 1];
        }

        root_.children.push_back(std::move(panel));
        solveLayout(root_, LayoutConstraints{theme::kCanvasWidth, theme::kCanvasHeight});
        focus_.restore(root_, graph_, std::string(kWatchedId));
    }

    std::string itemId_;
    std::string title_;
    bool continueWatching_ = false;
    Element root_;
    FocusGraph graph_;
    FocusController focus_;
    FocusAnimator animator_;
};

} // namespace ui
