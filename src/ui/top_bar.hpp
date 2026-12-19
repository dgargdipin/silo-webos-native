#pragma once

#include <string>
#include <string_view>

#include "ui/element.hpp"
#include "ui/strings.hpp"
#include "ui/theme.hpp"

namespace ui {

// Stable ids of the root-only Skyline top bar (P0-1). The wordmark is passive;
// every other item is focusable with Left/Right walking this exact order.
inline constexpr std::string_view kTopBarId = "topbar";
inline constexpr std::string_view kTopBarWordmarkId = "topbar-wordmark";
inline constexpr std::string_view kTopBarSearchId = "topbar-search";
inline constexpr std::string_view kTopBarHomeId = "topbar-home";
inline constexpr std::string_view kTopBarSourcesId = "topbar-sources";
inline constexpr std::string_view kTopBarEtherId = "topbar-ether";
inline constexpr std::string_view kTopBarEtherStatusId = "topbar-ether-status";
inline constexpr std::string_view kTopBarSlotId = "topbar-slot";

struct TopBarState {
    // Selected root tab: "home" or "sources".
    std::string selectedTab = "home";
    // Focused item id, empty when focus is in the root's content.
    std::string focusedId;
    // True when focus is in content: the bar paints at its dimmed surface.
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
                                int width, int height, bool selected) {
    Element e;
    e.type = ElementType::Button;
    e.id = std::move(id);
    e.text = std::move(text);
    e.focusable = true;
    e.style.text = theme::roleStyle(TextRole::Control, 25);
    e.style.centered = true;
    e.style.decoration = Decoration::Tab;
    if (!selected && e.id != state.focusedId) e.style.text.color = Rgb{201,201,207};
    e.style.width = AxisSize{width};
    e.style.height = AxisSize{height};
    const bool focused = e.id == state.focusedId;
    e.style.background = focused ? theme::topBarFocused()
                                 : (selected ? theme::topBarSelected() : theme::topBarRest());
    return e;
}

// Builds the top bar row placed inside the reserved topbar-slot of root
// routes. The slot already has the 88 px safe inset and 56 px top inset; this
// row is at y=56, h=64. Wordmark is never focusable and never in focus order.
inline Element buildTopBar(const TopBarState& state) {
    Element bar;
    bar.style.decoration = Decoration::Navigation;
    bar.id = std::string(kTopBarId);
    bar.style.flow = Flow::Row;
    bar.style.height = AxisSize{theme::kTopBarHeight};
    bar.style.gap = theme::kTopBarTabGap;
    bar.style.background = state.dimmed ? theme::topBarDimmed() : theme::topBarNormal();

    Element wordmark;
    wordmark.type = ElementType::Label;
    wordmark.id = std::string(kTopBarWordmarkId);
    wordmark.text = std::string(strings::kWordmark);
    wordmark.focusable = false;
    wordmark.style.width = AxisSize{theme::kTopBarWordmarkWidth};
    wordmark.style.height = AxisSize{64};
    wordmark.style.text = theme::roleStyle(TextRole::Heading, 24);
    bar.children.push_back(std::move(wordmark));

    Element leading;
    leading.id = "topbar-leading";
    leading.style.width = AxisSize{theme::largeText() ? 492 : 530};
    bar.children.push_back(std::move(leading));

    // Search carries its label, so it gets room for the word rather than the
    // icon-width slot that previously let its glyphs overrun the neighbour.
    bar.children.push_back(makeTopBarButton(
        std::string(kTopBarSearchId), std::string(strings::kTopBarSearch), state,
        theme::largeText() ? 160 : 138, theme::kTopBarHeight, false));

    bar.children.push_back(makeTopBarButton(
        std::string(kTopBarHomeId), std::string(strings::kTopBarHome), state, 136,
        theme::kTopBarHeight, state.selectedTab == "home"));
    bar.children.push_back(makeTopBarButton(
        std::string(kTopBarSourcesId), std::string(strings::kTopBarSources), state, theme::largeText() ? 194 : 168,
        theme::kTopBarHeight, state.selectedTab == "sources"));

    Element spacer;
    spacer.id = "topbar-spacer";
    spacer.style.height = AxisSize{1};
    bar.children.push_back(std::move(spacer));

    Element ether = makeTopBarButton(std::string(kTopBarEtherId),
                                     std::string(strings::kTopBarEther), state, 180,
                                     theme::kTopBarHeight, false);
    // Technical connection state sits in its own quiet line beneath the label
    // (never painted into the label's glyph box) and keeps the status colour
    // as its ink, passed through contrast-safe paint.
    ether.style.text.hidden = true;
    ether.style.padding = Insets{8, 2, 8, 0};
    Element name;
    name.id = "topbar-ether-name";
    name.text = ether.text;
    name.type = ElementType::Label;
    name.style.centered = true;
    name.style.text = theme::roleStyle(TextRole::Control, 23);
    name.style.height = AxisSize{34};
    ether.children.push_back(std::move(name));
    Element status;
    status.type = ElementType::Label;
    status.id = std::string(kTopBarEtherStatusId);
    status.text = state.etherState;
    status.focusable = false;
    status.style.centered = true;
    status.style.height = AxisSize{22};
    status.style.text = theme::roleStyle(TextRole::Caption, 14);
    status.style.text.color = state.etherStateColor;
    ether.children.push_back(std::move(status));
    bar.children.push_back(std::move(ether));
    return bar;
}

} // namespace ui
