#pragma once

#include <map>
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
    std::string id; // caller identity, returned by Open (stable across reorder)
    std::string title;
    std::string subtitle; // second caption line when supplied by the caller
    std::optional<float> progressFraction;
    std::string badge; // empty = no badge
    // Optional facts for the text-first marquee/caption (P0-3/P0-4). Empty or
    // zero means unknown and is never fabricated.
    std::string posterUrl;
    std::string backdropUrl;
    std::string logoUrl;
    std::string stillUrl;
    std::string overview;
    int year = 0;
    int runtimeMinutes = 0;
    std::string contentType; // movie, series, episode
    std::string seriesLabel;
    int positionSeconds = 0;
    int durationSeconds = 0;
    std::vector<RatingChip> ratings;
};

enum class HomeRowKind { ContinueWatching, RecentlyAdded, Ether };

// One horizontal shelf. Local rails are built from continueWatching and
// recentlyAdded; Ether sections keep the server's identity/label/order.
struct HomeRow {
    HomeRowKind kind = HomeRowKind::Ether;
    std::string sectionId;
    std::string title;
    std::vector<HomeCard> cards;
    bool thumbnail = false;
};

// Immutable Home snapshot. The caller orders Continue Watching and removes
// already-watched items before building it. A rail with no data is empty and
// is not drawn: Home never invents a title to fill a rail.
struct HomeModel {
    std::vector<HomeCard> continueWatching;
    std::vector<HomeCard> recentlyAdded;
    std::vector<HomeRow> etherSections;
    std::string etherStatus; // optional catalogue status line ("home-ether-status")
    std::string etherSaveStatus; // optional async settings save status ("home-ether-save-status")
    // Visible outcome of the last source edit initiated from Home (for example
    // a refused add/remove): the invoker must be able to show the result.
    std::string homeStatus; // optional source outcome line ("home-status")
};

// Home route: a passive focus marquee over a vertically virtualized row band.
// It performs no I/O, owns no playback and persists nothing; the caller
// performs whatever the returned action names.
class HomeScreen {
public:
    // Empty-state action card: the add-source route. Kept only when Home has no
    // rows, giving an empty installation an explicit honest entry point.
    static constexpr std::string_view kAddCardId = "home-add";
    // Historical action-card id kept for source compatibility; Home no longer
    // pins a Sources card (Sources lives in the root top bar).
    static constexpr std::string_view kSourcesCardId = "home-sources";
    // Cards per rail that fit the 1744 px content width for that rail's card
    // token; a longer rail scrolls with focus.
    static int visibleCards(int railIndex);
    static int visibleCardsFor(bool thumbnail);

    struct Result {
        enum class Kind { None, Open, ContextMenu, AddSource, Sources, Back, TopBar };
        Kind kind = Kind::None;
        std::string id; // the card id, set for Open and ContextMenu
        std::string title; // display title for ContextMenu
        bool fromContinueWatching = false;
    };

    HomeScreen(HomeModel model, FrameTime now);
    // Rebuilds the rails from a newer snapshot while keeping the focused card
    // by stable identity when it still exists (falling back to its nearest
    // surviving neighbour, then the next nonempty shelf, then Add source).
    void refresh(HomeModel model, FrameTime now);
    // The rails actually backed by data, in screen order.
    std::vector<std::string> visibleRailIds() const;
    // Row title/eyebrow for the currently previewed card (empty when Home has
    // no content).
    std::string previewRowTitle() const;

    const Element& root() const { return root_; }
    const FocusGraph& graph() const { return graph_; }
    const std::string& focusedId() const { return focusedElementId_; }
    FocusPose pose(std::string_view id, FrameTime now) const;

    const HomeCard* focusedCard() const;
    struct PrefetchTarget {
        std::string url;
        bool hero = false;
    };
    // Prioritized off-screen posters & adjacent hero backdrops around current
    // focus so horizontal and vertical scrolling feels instantaneous.
    std::vector<PrefetchTarget> prefetchTargets() const;
    Result handleKey(RemoteKey key, FrameTime now);

private:
    struct Position {
        int row = -1; // -1 = empty-state Add source action
        int index = 0;
        bool operator==(const Position&) const = default;
    };
    struct FocusSnapshot {
        bool add = true;
        std::string rowId;
        std::string cardId;
        int rowIndex = -1;
        int cardIndex = -1;
    };
    // Per-shelf viewport memory: the stable ID of the first materialized card
    // and its slot offset, plus the last focused/remembered item. Refresh
    // reconciles by these IDs (never by a bare index) so updating metadata or
    // progress does not slide the viewer's current card.
    struct ShelfAnchor {
        std::string anchorId;
        int anchorSlot = 0;
        int windowStart = 0;
        std::string lastItemId;
        int focusSlot = 0;
    };

    void rebuildRows();
    void recordShelfAnchor(int rowIndex);
    void reconcileShelfWindows(const std::vector<std::vector<std::string>>& oldCardOrder,
                               const std::vector<std::string>& oldRowKeys);
    void reconcileAfterRefresh(const FocusSnapshot& before,
                               const std::vector<std::vector<std::string>>& oldCardOrder);
    Position position() const;
    Position step(Position from, RemoteKey key) const;
    std::string cardElementId(int rowIndex, int cardIndex) const;
    std::string focusRowKey(int rowIndex) const;
    std::string railId(int rowIndex) const;
    std::string titleId(int rowIndex) const;
    std::string cardsId(int rowIndex) const;
    Element cardElement(int rowIndex, int cardIndex, const HomeCard& card) const;
    Element marqueeElement() const;
    Element rowElement(int rowIndex, int windowStart) const;
    void build();
    void seedPreviewFromFocus();
    void applyPosition(Position target);
    FocusSnapshot snapshotFocus() const;

    const HomeCard* previewCard() const;

    HomeModel model_;
    std::vector<HomeRow> rows_;
    Element root_;
    FocusGraph graph_;
    FocusController focus_;
    FocusAnimator animator_;
    std::vector<int> windowStart_;
    std::vector<std::string> rememberedCardId_;
    std::map<std::string, ShelfAnchor> shelfAnchors_;
    bool focusAdd_ = true;
    std::string focusRowId_;
    std::string focusCardId_;
    std::string focusedElementId_;
    int focusedRowIndex_ = -1;
    int focusedCardIndex_ = -1;
    // Marquee retains its last previewed card while focus is elsewhere.
    bool hasPreview_ = false;
    std::string previewRowId_;
    std::string previewCardId_;
    // Smooth 60fps shelf glides (vertical row change + horizontal window slide).
    float rowGlideFromY_ = 0.0f;
    FrameTime rowGlideStart_{};
    bool rowGlideActive_ = false;
    std::string stripGlideId_;
    float stripGlideFromX_ = 0.0f;
    FrameTime stripGlideStart_{};
    bool stripGlideActive_ = false;
};

} // namespace ui
