#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "ui/element.hpp"
#include "ui/focus.hpp"
#include "ui/input.hpp"

namespace ui {

// One Home card exactly as the caller already knows it. progressFraction is a
// known resume position over duration; nullopt means the progress is unknown,
// which must not be drawn as a 0% bar.
struct HomeCard {
    std::string id; // caller identity, returned by Open
    std::string title;
    std::string subtitle; // "S2 E4" or a duration
    std::optional<float> progressFraction;
    std::string badge; // empty = no badge
};

// Immutable Home snapshot. The caller orders Continue Watching and removes
// already-watched items before building it. A rail with no data is empty and
// is not drawn: Home never invents a title to fill a rail.
struct HomeModel {
    std::vector<HomeCard> continueWatching;
    std::vector<HomeCard> recentlyAdded;
};

// Home route: a hero for the focused card over two horizontal rails of poster
// cards. It performs no I/O, owns no playback and persists nothing; the caller
// performs whatever the returned action names.
class HomeScreen {
public:
    // Always-present action cards: the add-source route and the source list
    // (where links are managed). Neither is a rail.
    static constexpr std::string_view kAddCardId = "home-add";
    static constexpr std::string_view kSourcesCardId = "home-sources";
    // Cards per rail that fit the 1744 px content width for that rail's card
    // token; a longer rail scrolls with focus.
    static int visibleCards(int railIndex);

    struct Result {
        enum class Kind { None, Open, AddSource, Sources, Back };
        Kind kind = Kind::None;
        std::string id; // the card id, set only for Open
    };

    HomeScreen(HomeModel model, FrameTime now);
    // Rebuilds the rails from a newer snapshot while keeping the focused card
    // when it still exists. Returning from a route must not move the viewer.
    void refresh(HomeModel model, FrameTime now);
    // The rails actually drawn, in screen order (empty when their data is).
    std::vector<std::string> visibleRailIds() const;

    const Element& root() const { return root_; }
    const FocusGraph& graph() const { return graph_; }
    const std::string& focusedId() const { return focus_.focusedId(); }
    FocusPose pose(std::string_view id, FrameTime now) const;

    Result handleKey(RemoteKey key, FrameTime now);

private:
    // rail: -1 is the Add card, -2 the Sources card, 0 Continue Watching,
    // 1 Recently Added.
    static constexpr int kActionRail = -1;
    static constexpr int kSourcesRail = -2;
    struct Position {
        int rail = kActionRail;
        int index = 0;
        bool operator==(const Position&) const = default;
    };

    const std::vector<HomeCard>& rail(int railIndex) const;
    static std::string elementId(int railIndex, int index);
    static std::string elementIdFor(Position position);
    Position position() const;
    // Where a directional key lands; `from` when the edge clamps.
    Position step(Position from, RemoteKey key) const;
    // The tree neighbour for a key, empty when it is not in the window.
    std::string neighborId(Position from, RemoteKey key) const;
    Element cardElement(int railIndex, int index, const HomeCard& card) const;
    void appendRail(int railIndex, std::string_view title);
    void build(Position target);

    HomeModel model_;
    Element root_;
    FocusGraph graph_;
    FocusController focus_;
    FocusAnimator animator_;
    int windowStart_[2] = {0, 0};
};

} // namespace ui
