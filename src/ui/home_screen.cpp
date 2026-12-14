#include "ui/home_screen.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <string_view>

#include "ui/layout.hpp"

namespace ui {
namespace {

// M2 Home constants: 88 px safe-x, 516 px hero in the spec, shortened here to
// keep the hero and both rails inside 1080 rows.
constexpr int kSafeX = 88;
constexpr int kTopPadding = 32;
constexpr int kHeroHeight = 300;
constexpr int kAddCardWidth = 208;
constexpr int kCardWidth = 200; // 2:3 poster
constexpr int kCardHeight = 300;
constexpr int kCardGap = 24;
constexpr int kRailTitleHeight = 32;
constexpr int kRailGap = 8;
constexpr int kRailHeight = kRailTitleHeight + kRailGap + kCardHeight;
// Metadata sits under the poster area that fills the top of a card.
constexpr int kCardMetaTop = 216;
constexpr int kMetaHeight = 24;
constexpr int kProgressHeight = 6;
constexpr std::string_view kCwPrefix = "home-cw-";
constexpr std::string_view kRaPrefix = "home-ra-";
constexpr Rgb kProgressColor{0x5A, 0x9F, 0xD4};

Element label(std::string id, std::string text, int height) {
    Element e;
    e.type = ElementType::Label;
    e.id = std::move(id);
    e.text = std::move(text);
    e.style.height = AxisSize{height};
    return e;
}

// Window start that keeps `index` inside kVisibleCards, clamped to the rail.
int windowFor(int start, int index, int count) {
    if (index < start) start = index;
    if (index >= start + HomeScreen::kVisibleCards) start = index - HomeScreen::kVisibleCards + 1;
    return std::clamp(start, 0, std::max(0, count - HomeScreen::kVisibleCards));
}

} // namespace

HomeScreen::HomeScreen(HomeModel model, FrameTime now) : model_(std::move(model)) {
    (void)now;
    Position start;
    if (!model_.continueWatching.empty()) {
        start = {0, 0};
    } else if (!model_.recentlyAdded.empty()) {
        start = {1, 0};
    }
    build(start);
    animator_.reset(focus_.focusedId());
}

void HomeScreen::refresh(HomeModel model, FrameTime now) {
    (void)now;
    model_ = std::move(model);
    build(position()); // restore() falls back to the Add card when the card is gone
    animator_.reset(focus_.focusedId());
}

std::vector<std::string> HomeScreen::visibleRailIds() const {
    std::vector<std::string> rails;
    if (!model_.continueWatching.empty()) rails.push_back("home-cw-rail");
    if (!model_.recentlyAdded.empty()) rails.push_back("home-ra-rail");
    return rails;
}

std::string HomeScreen::elementId(int railIndex, int index) {
    return std::string(railIndex == 0 ? kCwPrefix : kRaPrefix) + std::to_string(index);
}

std::string HomeScreen::elementIdFor(Position position) {
    if (position.rail == kActionRail) return std::string(kAddCardId);
    if (position.rail == kSourcesRail) return std::string(kSourcesCardId);
    return elementId(position.rail, position.index);
}

const std::vector<HomeCard>& HomeScreen::rail(int railIndex) const {
    return railIndex == 0 ? model_.continueWatching : model_.recentlyAdded;
}

HomeScreen::Position HomeScreen::position() const {
    const std::string& id = focus_.focusedId();
    if (id == kAddCardId) return {};
    if (id == kSourcesCardId) return {kSourcesRail, 0};
    struct Prefix {
        std::string_view text;
        int rail;
    };
    for (const Prefix& prefix : {Prefix{kCwPrefix, 0}, Prefix{kRaPrefix, 1}}) {
        if (id.rfind(prefix.text, 0) != 0) continue;
        const char* first = id.data() + prefix.text.size();
        const char* last = id.data() + id.size();
        int index = -1;
        const auto [end, error] = std::from_chars(first, last, index);
        if (error == std::errc{} && end == last && index < (int)rail(prefix.rail).size())
            return {prefix.rail, index};
    }
    return {}; // the Add card
}

HomeScreen::Position HomeScreen::step(Position from, RemoteKey key) const {
    const auto& cw = model_.continueWatching;
    const auto& ra = model_.recentlyAdded;
    if (from.rail < 0) {
        // The action cards sit above the rails; Left/Right walk between them.
        if (key == RemoteKey::Right && from.rail == kActionRail) return {kSourcesRail, 0};
        if (key == RemoteKey::Left && from.rail == kSourcesRail) return {kActionRail, 0};
        // Down enters the first rail that has data.
        if (key == RemoteKey::Down) {
            if (!cw.empty()) return {0, 0};
            if (!ra.empty()) return {1, 0};
        }
        return from;
    }
    const int count = (int)rail(from.rail).size();
    switch (key) {
        case RemoteKey::Left:
            return from.index > 0 ? Position{from.rail, from.index - 1} : from;
        case RemoteKey::Right:
            return from.index + 1 < count ? Position{from.rail, from.index + 1} : from;
        case RemoteKey::Up:
            if (from.rail == 0) return {}; // Continue Watching sits under the action cards
            return cw.empty() ? Position{} : Position{0, std::min(from.index, (int)cw.size() - 1)};
        case RemoteKey::Down:
            if (from.rail == 1 || ra.empty()) return from; // the bottom rail clamps
            return {1, std::min(from.index, (int)ra.size() - 1)};
        default:
            return from;
    }
}

std::string HomeScreen::neighborId(Position from, RemoteKey key) const {
    const Position to = step(from, key);
    if (to == from) return {};
    if (to.rail < 0) return elementIdFor(to);
    const int shown = std::min((int)rail(to.rail).size(), windowStart_[to.rail] + kVisibleCards);
    return to.index >= windowStart_[to.rail] && to.index < shown ? elementId(to.rail, to.index)
                                                                 : std::string();
}

Element HomeScreen::cardElement(int railIndex, int index, const HomeCard& card) const {
    Element e;
    e.type = ElementType::Button;
    e.id = elementId(railIndex, index);
    e.text = card.title;
    e.focusable = true;
    e.style.width = AxisSize{kCardWidth};
    e.style.height = AxisSize{kCardHeight};
    e.style.flow = Flow::Column;
    e.style.padding = Insets{0, kCardMetaTop, 0, 0};
    e.style.gap = 4;
    if (!card.subtitle.empty())
        e.children.push_back(label(e.id + "-subtitle", card.subtitle, kMetaHeight));
    if (!card.badge.empty()) e.children.push_back(label(e.id + "-badge", card.badge, kMetaHeight));
    if (card.progressFraction) {
        const float fraction = std::clamp(*card.progressFraction, 0.0f, 1.0f);
        Element bar;
        bar.id = e.id + "-progress";
        bar.style.width = AxisSize{(int)std::lround(fraction * kCardWidth)};
        bar.style.height = AxisSize{kProgressHeight};
        bar.style.background = kProgressColor;
        e.children.push_back(std::move(bar));
    }
    return e;
}

void HomeScreen::appendRail(int railIndex, std::string_view title) {
    const auto& cards = rail(railIndex);
    const std::string prefix(railIndex == 0 ? kCwPrefix : kRaPrefix);

    Element railBox;
    railBox.id = prefix + "rail";
    railBox.style.flow = Flow::Column;
    railBox.style.gap = kRailGap;
    railBox.style.height = AxisSize{kRailHeight};
    railBox.children.push_back(label(prefix + "title", std::string(title), kRailTitleHeight));

    Element row;
    row.id = prefix + "cards";
    row.style.flow = Flow::Row;
    row.style.gap = kCardGap;
    row.style.height = AxisSize{kCardHeight};
    row.style.clipChildren = true;

    const int end = std::min((int)cards.size(), windowStart_[railIndex] + kVisibleCards);
    for (int i = windowStart_[railIndex]; i < end; ++i) {
        row.children.push_back(cardElement(railIndex, i, cards[i]));
        const std::string id = elementId(railIndex, i);
        graph_.landingOrder.push_back(id);
        const Position position{railIndex, i};
        graph_.neighbors[id] = Neighbors{neighborId(position, RemoteKey::Up),
                                         neighborId(position, RemoteKey::Down),
                                         neighborId(position, RemoteKey::Left),
                                         neighborId(position, RemoteKey::Right)};
    }
    railBox.children.push_back(std::move(row));
    root_.children.push_back(std::move(railBox));
}

void HomeScreen::build(Position target) {
    const int counts[2] = {(int)model_.continueWatching.size(), (int)model_.recentlyAdded.size()};
    for (int railIndex = 0; railIndex < 2; ++railIndex) {
        windowStart_[railIndex] =
            std::clamp(windowStart_[railIndex], 0, std::max(0, counts[railIndex] - kVisibleCards));
        if (target.rail == railIndex)
            windowStart_[railIndex] =
                windowFor(windowStart_[railIndex], target.index, counts[railIndex]);
    }

    root_ = Element{};
    root_.id = "home-root";
    root_.style.flow = Flow::Column;
    root_.style.padding = Insets{kSafeX, kTopPadding, kSafeX, 0};
    root_.style.gap = kCardGap;

    const HomeCard* hero = target.rail >= 0 && target.index < (int)rail(target.rail).size()
                               ? &rail(target.rail)[target.index]
                               : nullptr;

    Element heroRow;
    heroRow.id = "home-hero-row";
    heroRow.style.flow = Flow::Row;
    heroRow.style.height = AxisSize{kHeroHeight};
    heroRow.style.gap = kCardGap;
    Element heroArea;
    heroArea.id = "home-hero"; // never focusable: its focus stays settled
    heroArea.style.flow = Flow::Column;
    heroArea.style.gap = 8;
    heroArea.children.push_back(label("home-hero-title", hero ? hero->title : "Your library", 48));
    heroArea.children.push_back(
        label("home-hero-subtitle",
              hero ? hero->subtitle
                   : (counts[0] == 0 && counts[1] == 0
                          ? "No titles yet. Add a source to get started."
                          : "Choose a title or add a source."),
              32));
    heroRow.children.push_back(std::move(heroArea));

    Element add;
    add.type = ElementType::Button;
    add.id = std::string(kAddCardId);
    add.text = "+ Add source";
    add.focusable = true;
    add.style.width = AxisSize{kAddCardWidth};
    add.style.height = AxisSize{kHeroHeight};
    heroRow.children.push_back(std::move(add));

    Element sources;
    sources.type = ElementType::Button;
    sources.id = std::string(kSourcesCardId);
    sources.text = "Sources";
    sources.focusable = true;
    sources.style.width = AxisSize{kAddCardWidth};
    sources.style.height = AxisSize{kHeroHeight};
    heroRow.children.push_back(std::move(sources));
    root_.children.push_back(std::move(heroRow));

    graph_ = FocusGraph{};
    graph_.landingOrder.push_back(std::string(kAddCardId));
    graph_.landingOrder.push_back(std::string(kSourcesCardId));
    const Position addPosition;
    graph_.neighbors[std::string(kAddCardId)] =
        Neighbors{neighborId(addPosition, RemoteKey::Up), neighborId(addPosition, RemoteKey::Down),
                  neighborId(addPosition, RemoteKey::Left), neighborId(addPosition, RemoteKey::Right)};
    const Position sourcesPosition{kSourcesRail, 0};
    graph_.neighbors[std::string(kSourcesCardId)] =
        Neighbors{neighborId(sourcesPosition, RemoteKey::Up),
                  neighborId(sourcesPosition, RemoteKey::Down),
                  neighborId(sourcesPosition, RemoteKey::Left),
                  {}};
    if (counts[0] > 0) appendRail(0, "Continue Watching");
    if (counts[1] > 0) appendRail(1, "Recently Added");

    solveLayout(root_, LayoutConstraints{1920, 1080});
    focus_.restore(root_, graph_, elementIdFor(target));
}

HomeScreen::Result HomeScreen::handleKey(RemoteKey key, FrameTime now) {
    switch (key) {
        case RemoteKey::Enter: {
            const Position at = position();
            if (at.rail == kActionRail) return {Result::Kind::AddSource, {}};
            if (at.rail == kSourcesRail) return {Result::Kind::Sources, {}};
            const HomeCard& card = rail(at.rail)[at.index];
            // An entry without an identity cannot be opened, so nothing is claimed.
            if (card.id.empty()) return {};
            return {Result::Kind::Open, card.id};
        }
        case RemoteKey::Back:
            return {Result::Kind::Back, {}};
        case RemoteKey::Up:
        case RemoteKey::Down:
        case RemoteKey::Left:
        case RemoteKey::Right: {
            const Position from = position();
            const Position to = step(from, key);
            if (to == from) return {}; // clamped edge
            build(to);
            animator_.retarget(focus_.focusedId(), now);
            return {};
        }
        default:
            return {};
    }
}

} // namespace ui
