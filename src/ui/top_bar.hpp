#pragma once

#include <string>
#include <string_view>

#include "ui/element.hpp"
#include "ui/strings.hpp"
#include "ui/theme.hpp"

namespace ui {

// Stable ids of the root-only Skyline top bar (Apple TV / Silo tvOS style).
// The wordmark is passive; every other item is focusable in exact Left/Right order.
inline constexpr std::string_view kTopBarId = "topbar";
inline constexpr std::string_view kTopBarWordmarkId = "topbar-wordmark";
inline constexpr std::string_view kTopBarSearchId = "topbar-search";
inline constexpr std::string_view kTopBarHomeId = "topbar-home";
inline constexpr std::string_view kTopBarLibrariesId = "topbar-libraries";
inline constexpr std::string_view kTopBarCollectionsId = "topbar-collections";
inline constexpr std::string_view kTopBarSourcesId = "topbar-sources";
inline constexpr std::string_view kTopBarEtherId = "topbar-ether";
inline constexpr std::string_view kTopBarEtherStatusId = "topbar-ether-status";
inline constexpr std::string_view kTopBarSlotId = "topbar-slot";

struct TopBarState {
    // Selected root tab: "home", "libraries", "collections", or "sources".
    std::string selectedTab = "home";
    // Focused item id, empty when focus is in the root's content.
    std::string focusedId;
    // True when focus is in content: the bar paints quieter behind content focus.
    bool dimmed = false;
    // Honest Ether action state, as text plus a status colour.
    std::string etherState = "not configured";
    Rgb etherStateColor = theme::kStatusUnconfigured;
};

inline Rgb topBarItemBackground(const TopBarState& state, std::string_view id, bool selected,
                                bool focusable) {
    if (!focusable) return {};
    if (id == state.focusedId) return theme::topBarFocused();
    if (selected) return theme::topBarSelected();
    return theme::topBarRest();
}

inline Element makeTopBarButton(std::string id, std::string text, const TopBarState& state,
                                int width, int height, bool selected,
                                IconKind icon = IconKind::None) {
    Element e;
    e.type = ElementType::Button;
    e.id = std::move(id);
    e.text = std::move(text);
    e.focusable = true;
    e.style.text = theme::weightedStyle(TextRole::Control, FontWeight::SemiBold, 23);
    e.style.centered = true;
    e.style.decoration = Decoration::Tab;
    e.style.radius = height / 2;
    e.style.icon = icon;
    e.style.iconSize = 26;
    if (icon == IconKind::Search) e.style.text.hidden = true;
    const bool focused = e.id == state.focusedId;
    if (!selected && !focused) e.style.text.color = Rgb{208, 212, 222};
    e.style.width = AxisSize{width};
    e.style.height = AxisSize{height};
    if (focused) {
        e.style.background = theme::topBarFocused();
        e.style.opacity = 255;
    } else if (selected) {
        e.style.background = Rgb{255, 255, 255};
        e.style.opacity = state.dimmed ? 32 : 46;
        e.style.borderColor = Rgb{255, 255, 255};
        e.style.borderAlpha = 36;
        e.style.borderWidth = 1;
    } else {
        e.style.background = theme::topBarRest();
        e.style.opacity = 0;
    }
    return e;
}

// Builds the floating Apple TV Skyline top bar at y=56, h=64 inside the
// reserved topbar-slot of root routes. Wordmark is passive on the left,
// translucent capsule pill nav sits centered, and Search + compact Ether
// status button float cleanly on the right.
inline Element buildTopBar(const TopBarState& state) {
    Element bar;
    bar.style.decoration = Decoration::Navigation;
    bar.id = std::string(kTopBarId);
    bar.style.flow = Flow::Row;
    bar.style.height = AxisSize{theme::kTopBarHeight};
    bar.style.gap = 12;
    bar.style.background = state.dimmed ? theme::topBarDimmed() : theme::topBarNormal();

    // Left: crisp widely-tracked SILO wordmark
    Element wordmark;
    wordmark.type = ElementType::Label;
    wordmark.id = std::string(kTopBarWordmarkId);
    wordmark.text = std::string(strings::kWordmark);
    wordmark.focusable = false;
    wordmark.style.width = AxisSize{132};
    wordmark.style.height = AxisSize{theme::kTopBarHeight};
    wordmark.style.text = theme::weightedStyle(TextRole::Heading, FontWeight::ExtraBold, 28);
    wordmark.style.text.letterSpacingPx = 6;
    wordmark.style.text.color = state.dimmed ? Rgb{215, 220, 230} : Rgb{248, 249, 252};
    bar.children.push_back(std::move(wordmark));

    constexpr int kTabH = 52;
    const bool large = theme::largeText();
    const int wSearch = large ? 76 : 64;
    const int wHome = large ? 144 : 124;
    const int wLibraries = large ? 180 : 162;
    const int wCollections = large ? 210 : 186;
    const int wSources = large ? 168 : 148;
    const int pillWidth = 12 + wSearch + 6 + wHome + 6 + wLibraries + 6 + wCollections + 6 + wSources;
    const int barContentW = theme::kCanvasWidth - 2 * theme::kSafeMargin;
    const int leadingWidth = std::max(0, (barContentW - pillWidth) / 2 - 132 - 24);

    Element leading;
    leading.id = "topbar-leading";
    leading.style.width = AxisSize{leadingWidth};
    bar.children.push_back(std::move(leading));

    // Center: translucent glass capsule holding Search / Home / Libraries / Collections / Sources
    Element pill;
    pill.id = "topbar-pill";
    pill.style.flow = Flow::Row;
    pill.style.width = AxisSize{pillWidth};
    pill.style.height = AxisSize{theme::kTopBarHeight};
    pill.style.padding = Insets{6, 6, 6, 6};
    pill.style.gap = 6;
    pill.style.decoration = Decoration::Glass;
    pill.style.background = Rgb{24, 26, 34};
    pill.style.opacity = state.dimmed ? 185 : 233;
    pill.style.radius = theme::kTopBarHeight / 2;
    pill.style.borderColor = Rgb{255, 255, 255};
    pill.style.borderAlpha = 32;
    pill.style.borderWidth = 1;

    pill.children.push_back(makeTopBarButton(
        std::string(kTopBarSearchId), std::string(strings::kTopBarSearch), state,
        wSearch, kTabH, false, IconKind::Search));
    pill.children.push_back(makeTopBarButton(
        std::string(kTopBarHomeId), std::string(strings::kTopBarHome), state,
        wHome, kTabH, state.selectedTab == "home"));
    pill.children.push_back(makeTopBarButton(
        std::string(kTopBarLibrariesId), "Libraries", state,
        wLibraries, kTabH, state.selectedTab == "libraries"));
    pill.children.push_back(makeTopBarButton(
        std::string(kTopBarCollectionsId), "Collections", state,
        wCollections, kTabH, state.selectedTab == "collections"));
    pill.children.push_back(makeTopBarButton(
        std::string(kTopBarSourcesId), std::string(strings::kTopBarSources), state,
        wSources, kTabH, state.selectedTab == "sources"));
    bar.children.push_back(std::move(pill));

    Element spacer;
    spacer.id = "topbar-spacer";
    spacer.style.height = AxisSize{1};
    bar.children.push_back(std::move(spacer));

    const bool showStatusText =
        state.etherState == strings::kTopBarEtherOffline ||
        state.etherState == strings::kTopBarEtherUnauthorized;
    const int statusWidth = showStatusText
                                ? std::max(84, int(state.etherState.size()) * 10 + 12)
                                : 0;
    const int nameWidth = large ? 96 : 80;
    const int etherGap = 8;
    const int etherPadX = 18;
    const int etherWidth =
        etherPadX + 10 + etherGap + nameWidth +
        (showStatusText ? (etherGap + statusWidth) : 0) + etherPadX;

    // Right: sleek compact glass Ether pill with colored status dot + single-line label
    const bool etherFocused = std::string(kTopBarEtherId) == state.focusedId;
    Element ether;
    ether.type = ElementType::Button;
    ether.id = std::string(kTopBarEtherId);
    ether.text = std::string(strings::kTopBarEther);
    ether.focusable = true;
    ether.style.decoration = Decoration::Glass;
    ether.style.flow = Flow::Row;
    ether.style.padding = Insets{etherPadX, 0, etherPadX, 0};
    ether.style.gap = etherGap;
    ether.style.width = AxisSize{etherWidth};
    ether.style.height = AxisSize{theme::kTopBarHeight};
    ether.style.radius = theme::kTopBarHeight / 2;
    ether.style.text.hidden = true;
    ether.style.background = etherFocused ? theme::topBarFocused() : Rgb{24, 26, 34};
    ether.style.opacity = etherFocused ? 255 : (state.dimmed ? 165 : 210);
    ether.style.borderColor = Rgb{255, 255, 255};
    ether.style.borderAlpha = etherFocused ? 0 : 32;
    ether.style.borderWidth = 1;

    // Small vertical wrapper keeps the status dot centered next to the label
    Element dotWrap;
    dotWrap.id = "topbar-ether-dot-wrap";
    dotWrap.style.flow = Flow::Column;
    dotWrap.style.width = AxisSize{10};
    dotWrap.style.height = AxisSize{theme::kTopBarHeight};
    dotWrap.style.padding = Insets{0, (theme::kTopBarHeight - 10) / 2, 0, 0};
    Element dot;
    dot.id = "topbar-ether-dot";
    dot.style.width = AxisSize{10};
    dot.style.height = AxisSize{10};
    dot.style.radius = 5;
    dot.style.background = state.etherStateColor;
    dotWrap.children.push_back(std::move(dot));
    ether.children.push_back(std::move(dotWrap));

    Element name;
    name.id = "topbar-ether-name";
    name.text = std::string(strings::kTopBarEther);
    name.type = ElementType::Label;
    name.style.width = AxisSize{nameWidth};
    name.style.height = AxisSize{theme::kTopBarHeight};
    name.style.text = theme::weightedStyle(TextRole::Control, FontWeight::SemiBold, 22);
    name.style.text.color = etherFocused ? theme::kTextOnLight : Rgb{235, 237, 244};
    ether.children.push_back(std::move(name));

    // Preserve status element ID in the tree only when visible (avoids a
    // trailing empty gap when healthy/loaded).
    if (showStatusText) {
        Element status;
        status.type = ElementType::Label;
        status.id = std::string(kTopBarEtherStatusId);
        status.text = state.etherState;
        status.focusable = false;
        status.style.width = AxisSize{statusWidth};
        status.style.height = AxisSize{theme::kTopBarHeight};
        status.style.text = theme::weightedStyle(TextRole::Caption, FontWeight::Medium, 15);
        status.style.text.color = state.etherStateColor;
        ether.children.push_back(std::move(status));
    }

    bar.children.push_back(std::move(ether));
    return bar;
}

} // namespace ui
