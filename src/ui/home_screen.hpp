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
// already-watched items before building it.
struct HomeModel {
    std::vector<HomeCard> continueWatching;
    std::vector<HomeCard> recentlyAdded;
};

// Home route: a hero for the focused card over two horizontal rails of poster
// cards. It performs no I/O, owns no playback and persists nothing; the caller
// performs whatever the returned action names.
class HomeScreen {
public:
    // Always-present action card that opens the add-source route.
    static constexpr std::string_view kAddCardId = "home-add";
    // Cards per rail laid out at once; a longer rail scrolls with focus.
    static constexpr int kVisibleCards = 7;

    struct Result {
        enum class Kind { None, Open, AddSource, Back };
        Kind kind = Kind::None;
        std::string id; // the card id, set only for Open
    };

    HomeScreen(HomeModel model, FrameTime now);

    const Element& root() const { return root_; }
    const FocusGraph& graph() const { return graph_; }
    const std::string& focusedId() const { return focus_.focusedId(); }
    FocusPose pose(std::string_view id, FrameTime now) const { return animator_.pose(id, now); }

    Result handleKey(RemoteKey key, FrameTime now);

private:
    // rail: -1 is the Add card, 0 Continue Watching, 1 Recently Added.
    struct Position {
        int rail = -1;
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
