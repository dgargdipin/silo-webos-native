#include "ui/home_screen.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <set>
#include <string_view>

#include "ui/layout.hpp"
#include "ui/strings.hpp"
#include "ui/theme.hpp"
#include "ui/top_bar.hpp"

namespace ui {
namespace {

constexpr int kSafeX = theme::kSafeMargin;
constexpr int kTopPad = 0;
constexpr int kProgressInsetX = 10;
constexpr int kProgressInsetY = 8;
int captionHeight() {
    return theme::kHomeCaptionGap + theme::typeScale(theme::kHomeCaptionTitleSize) +
           theme::kHomeCaptionLineGap + theme::typeScale(theme::kHomeCaptionSubtitleSize);
}
constexpr int kMarqueeHeight = theme::kRowBandStartY - theme::kHomeTopBarSlotHeight;
constexpr int kRowsBandHeight =
    theme::kCanvasHeight - theme::kRowBandStartY;
constexpr int kRowGap = 24;
constexpr std::string_view kCwPrefix = "home-cw-";
constexpr std::string_view kRaPrefix = "home-ra-";
constexpr std::string_view kEtherPrefix = "home-ether-";
constexpr std::string_view kMarqueeEmptySpacerId = "home-marquee-spacer";
constexpr int kMaxEtherRowCards = 20;

std::string upperAscii(std::string text) {
    for (char& c : text)
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return text;
}

std::string railTitle(HomeRowKind kind) {
    switch (kind) {
        case HomeRowKind::ContinueWatching: return std::string(strings::kContinueWatching);
        case HomeRowKind::RecentlyAdded: return std::string(strings::kRecentlyAdded);
        case HomeRowKind::Ether: break;
    }
    return std::string(strings::kEtherCatalogueFallback);
}

std::string formatDurationMinutes(int totalMinutes) {
    if (totalMinutes <= 0) return {};
    const int hours = totalMinutes / 60;
    const int mins = totalMinutes % 60;
    if (hours > 0 && mins > 0) return std::to_string(hours) + "h " + std::to_string(mins) + "m";
    if (hours > 0) return std::to_string(hours) + "h";
    return std::to_string(mins) + "m";
}

std::string prettyContentType(std::string_view type) {
    if (type.empty()) return {};
    std::string out(type);
    out[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(out[0])));
    if (out == "Show") return "Series";
    return out;
}

std::string resumeCaption(const HomeCard& card) {
    if (card.positionSeconds > 0 && card.durationSeconds > card.positionSeconds) {
        const int remaining = card.durationSeconds - card.positionSeconds;
        const int minutes = std::max(1, (remaining + 59) / 60);
        return formatDurationMinutes(minutes) + " left";
    }
    if (card.progressFraction) {
        const float fraction = std::clamp(*card.progressFraction, 0.0f, 1.0f);
        const long long percent = std::llround(fraction * 100.0f);
        return std::to_string(percent) + "% watched";
    }
    return {};
}

std::string cardSecondLine(const HomeCard& card) {
    if (!card.subtitle.empty()) return card.subtitle;
    return resumeCaption(card);
}

std::string marqueeMeta(const HomeCard& card, const std::string& second) {
    std::vector<std::string> parts;
    // card.badge is already rendered as the leading glass badge chip in
    // home-marquee-meta-row; do not duplicate it in the trailing metadata line.
    if (card.year > 0 && card.badge != std::to_string(card.year)) parts.push_back(std::to_string(card.year));
    if (!card.contentType.empty()) parts.push_back(prettyContentType(card.contentType));
    if (card.runtimeMinutes > 0) parts.push_back(formatDurationMinutes(card.runtimeMinutes));
    if (!card.seriesLabel.empty()) parts.push_back(card.seriesLabel);
    if (card.positionSeconds > 0 && card.durationSeconds > 0) {
        const std::string caption = resumeCaption(card);
        if (!caption.empty()) parts.push_back(caption);
    } else if (!second.empty() && second != card.badge &&
               std::find(parts.begin(), parts.end(), second) == parts.end()) {
        parts.push_back(second);
    }
    std::string out;
    for (const std::string& part : parts) {
        if (part.empty()) continue;
        if (!out.empty()) out += " \xC2\xB7 ";
        out += part;
    }
    return out;
}

int cardWidthFor(bool thumbnail) {
    return thumbnail ? theme::kHomeThumbWidth : theme::kHomePosterWidth;
}

int cardHeightFor(bool thumbnail) {
    return thumbnail ? theme::kHomeThumbHeight : theme::kHomePosterHeight;
}

int stripHeightFor(bool thumbnail) {
    return cardHeightFor(thumbnail) + captionHeight();
}

int rowHeightFor(const HomeRow& row) {
    return theme::typeScale(theme::kHomeHeaderHeight) + theme::kHomeHeaderGap +
           stripHeightFor(row.thumbnail);
}

int windowFor(int start, int index, int count, int visible) {
    if (index < start) start = index;
    if (index >= start + visible) start = index - visible + 1;
    return std::clamp(start, 0, std::max(0, count - visible));
}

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

} // namespace

HomeScreen::HomeScreen(HomeModel model, FrameTime now) : model_(std::move(model)) {
    (void)now;
    rebuildRows();
    focusAdd_ = rows_.empty();
    focusRowId_.clear();
    focusCardId_.clear();
    focusedRowIndex_ = -1;
    focusedCardIndex_ = -1;
    if (!rows_.empty()) {
        const HomeRow& first = rows_.front();
        focusAdd_ = false;
        focusRowId_ = focusRowKey(0);
        focusCardId_ = first.cards.front().id;
        focusedRowIndex_ = 0;
        focusedCardIndex_ = 0;
        focusedElementId_ = cardElementId(0, 0);
    } else {
        focusedElementId_ = std::string(kAddCardId);
    }
    seedPreviewFromFocus();
    build();
    animator_.reset(focus_.focusedId());
}

std::string HomeScreen::focusRowKey(int rowIndex) const {
    const HomeRow& row = rows_[rowIndex];
    switch (row.kind) {
        case HomeRowKind::ContinueWatching: return "cw";
        case HomeRowKind::RecentlyAdded: return "ra";
        case HomeRowKind::Ether: return "ether:" + row.sectionId;
    }
    return {};
}

void HomeScreen::rebuildRows() {
    rows_.clear();
    if (!model_.continueWatching.empty()) {
        HomeRow row;
        row.kind = HomeRowKind::ContinueWatching;
        row.title = railTitle(row.kind);
        row.cards = model_.continueWatching;
        row.thumbnail = true;
        rows_.push_back(std::move(row));
    }
    if (!model_.recentlyAdded.empty()) {
        HomeRow row;
        row.kind = HomeRowKind::RecentlyAdded;
        row.title = railTitle(row.kind);
        row.cards = model_.recentlyAdded;
        row.thumbnail = false;
        rows_.push_back(std::move(row));
    }
    for (const HomeRow& section : model_.etherSections) {
        if (section.cards.empty()) continue;
        HomeRow row;
        row.kind = HomeRowKind::Ether;
        row.sectionId = section.sectionId;
        row.title = section.title.empty() ? std::string(strings::kEtherCatalogueFallback)
                                          : section.title;
        row.thumbnail = section.thumbnail;
        std::set<std::string> seen;
        for (const HomeCard& card : section.cards) {
            if (card.id.empty() || !seen.insert(card.id).second) continue;
            row.cards.push_back(card);
            if (row.cards.size() >= kMaxEtherRowCards) break;
        }
        if (!row.cards.empty()) rows_.push_back(std::move(row));
    }
    // Keep each surviving shelf's viewport anchor and remembered item by its
    // stable row key; only shelves with no prior state start at the origin.
    windowStart_.assign(rows_.size(), 0);
    rememberedCardId_.assign(rows_.size(), {});
}

void HomeScreen::recordShelfAnchor(int rowIndex) {
    if (rowIndex < 0 || rowIndex >= (int)rows_.size()) return;
    const HomeRow& row = rows_[rowIndex];
    if (row.cards.empty()) return;
    const int start = std::clamp(windowStart_[rowIndex], 0, (int)row.cards.size() - 1);
    ShelfAnchor& anchor = shelfAnchors_[focusRowKey(rowIndex)];
    anchor.anchorId = row.cards[start].id;
    anchor.windowStart = start;
    anchor.lastItemId =
        (focusedRowIndex_ == rowIndex && !focusCardId_.empty())
            ? focusCardId_
            : (start < (int)row.cards.size() ? row.cards[start].id : std::string());
    anchor.focusSlot = focusedRowIndex_ == rowIndex
                           ? focusedCardIndex_ - start
                           : 0;
}


void HomeScreen::seedPreviewFromFocus() {
    if (focusAdd_ || focusedRowIndex_ < 0 || focusedRowIndex_ >= (int)rows_.size()) return;
    const HomeCard* card = focusedCard();
    if (!card) return;
    hasPreview_ = true;
    previewRowId_ = focusRowId_;
    previewCardId_ = card->id;
}

void HomeScreen::refresh(HomeModel model, FrameTime now) {
    (void)now;
    const FocusSnapshot before = snapshotFocus();
    std::vector<std::vector<std::string>> oldOrder;
    std::vector<std::string> oldRowKeys;
    oldOrder.reserve(rows_.size());
    oldRowKeys.reserve(rows_.size());
    for (int r = 0; r < (int)rows_.size(); ++r) {
        std::vector<std::string> ids;
        for (const HomeCard& card : rows_[r].cards) ids.push_back(card.id);
        oldOrder.push_back(std::move(ids));
        oldRowKeys.push_back(focusRowKey(r));
    }
    model_ = std::move(model);
    rebuildRows();
    reconcileAfterRefresh(before, oldOrder);
    reconcileShelfWindows(oldOrder, oldRowKeys);
    seedPreviewFromFocus();
    build();
    animator_.reset(focus_.focusedId());
}

void HomeScreen::reconcileAfterRefresh(
    const FocusSnapshot& before,
    const std::vector<std::vector<std::string>>& oldCardOrder) {
    focusAdd_ = false;
    focusRowId_.clear();
    focusCardId_.clear();
    focusedRowIndex_ = -1;
    focusedCardIndex_ = -1;
    if (rows_.empty()) {
        focusAdd_ = true;
        focusedElementId_ = std::string(kAddCardId);
        hasPreview_ = false;
        return;
    }
    if (before.add) {
        // Before any navigation an empty Home that gains content lands on the
        // first card, matching cold entry.
        focusRowId_ = focusRowKey(0);
        focusCardId_ = rows_[0].cards.front().id;
        focusedRowIndex_ = 0;
        focusedCardIndex_ = 0;
        focusedElementId_ = cardElementId(0, 0);
        return;
    }
    int rowIndex = -1;
    for (int r = 0; r < (int)rows_.size(); ++r)
        if (focusRowKey(r) == before.rowId) {
            rowIndex = r;
            break;
        }
    if (rowIndex >= 0) {
        const HomeRow& row = rows_[rowIndex];
        const bool isContinue = row.kind == HomeRowKind::ContinueWatching ||
                                row.sectionId == "home.continue" ||
                                row.sectionId == "continue_watching";
        static const std::vector<std::string> kEmptyPrior;
        const std::vector<std::string>& prior =
            before.rowIndex >= 0 && before.rowIndex < (int)oldCardOrder.size()
                ? oldCardOrder[before.rowIndex]
                : kEmptyPrior;
        int cardIndex = -1;
        // On Continue Watching, when a newly played or bumped item lands at
        // slot 0 while the viewer was at the front of the rail, focus the new
        // slot-0 item instead of following the shifted old card to the right.
        if (isContinue && !row.cards.empty() && !prior.empty() &&
            before.cardIndex == 0 && row.cards[0].id != prior[0]) {
            cardIndex = 0;
        }
        if (cardIndex < 0) {
            for (int c = 0; c < (int)row.cards.size(); ++c)
                if (row.cards[c].id == before.cardId) {
                    cardIndex = c;
                    break;
                }
        }
        if (cardIndex < 0 && !row.cards.empty()) {
            // Nearest surviving neighbour in the same shelf using the prior
            // order: search forward from the old position, then backward.
            // On Continue Watching, if the focused episode was just finished or
            // marked watched and its replacement (next episode) arrived in the
            // same slot or at the front of the rail, land focus on the new card.
            if (isContinue && !prior.empty()) {
                const auto isNewCard = [&](const std::string& cid) {
                    return std::find(prior.begin(), prior.end(), cid) == prior.end();
                };
                const int sameSlot =
                    std::clamp(before.cardIndex, 0, (int)row.cards.size() - 1);
                if (isNewCard(row.cards[sameSlot].id)) {
                    cardIndex = sameSlot;
                } else if (isNewCard(row.cards[0].id)) {
                    cardIndex = 0;
                }
            }
            const int oldIndex = std::clamp(before.cardIndex, 0,
                                            std::max(0, (int)prior.size() - 1));
            for (int i = oldIndex; i < (int)prior.size() && cardIndex < 0; ++i) {
                if (prior[i] == before.cardId) continue;
                for (int c = 0; c < (int)row.cards.size(); ++c)
                    if (row.cards[c].id == prior[i]) {
                        cardIndex = c;
                        break;
                    }
            }
            for (int i = oldIndex - 1; i >= 0 && cardIndex < 0; --i) {
                for (int c = 0; c < (int)row.cards.size(); ++c)
                    if (row.cards[c].id == prior[i]) {
                        cardIndex = c;
                        break;
                    }
            }
            if (cardIndex < 0)
                cardIndex = std::clamp(before.cardIndex, 0, (int)row.cards.size() - 1);
        }
        if (cardIndex >= 0) {
            focusedRowIndex_ = rowIndex;
            focusedCardIndex_ = cardIndex;
        }
    }
    if (focusedRowIndex_ < 0) {
        // The shelf vanished: nearest nonempty shelf fallback by row order.
        const int candidate = std::clamp(before.rowIndex, 0, (int)rows_.size() - 1);
        focusedRowIndex_ = candidate;
        focusedCardIndex_ = 0;
    }
    focusRowId_ = focusRowKey(focusedRowIndex_);
    focusCardId_ = rows_[focusedRowIndex_].cards[focusedCardIndex_].id;
    focusedElementId_ = cardElementId(focusedRowIndex_, focusedCardIndex_);
}

void HomeScreen::reconcileShelfWindows(
    const std::vector<std::vector<std::string>>& oldCardOrder,
    const std::vector<std::string>& oldRowKeys) {
    for (int r = 0; r < (int)rows_.size(); ++r) {
        const HomeRow& row = rows_[r];
        if (row.cards.empty()) continue;
        const std::string key = focusRowKey(r);
        const auto anchorIt = shelfAnchors_.find(key);
        const int visible = visibleCardsFor(row.thumbnail);
        auto findNew = [&](const std::string& id) {
            if (id.empty()) return -1;
            for (int c = 0; c < (int)row.cards.size(); ++c)
                if (row.cards[c].id == id) return c;
            return -1;
        };
        const bool isContinue = row.kind == HomeRowKind::ContinueWatching ||
                                row.sectionId == "home.continue" ||
                                row.sectionId == "continue_watching";
        bool continueFrontChanged = false;
        if (isContinue) {
            for (int i = 0; i < (int)oldRowKeys.size(); ++i) {
                if (oldRowKeys[i] == key && i < (int)oldCardOrder.size() &&
                    !oldCardOrder[i].empty() && row.cards[0].id != oldCardOrder[i][0]) {
                    continueFrontChanged = true;
                    break;
                }
            }
        }
        int start = 0;
        if (continueFrontChanged) {
            start = 0;
            if (focusedRowIndex_ == r && focusedCardIndex_ == 0)
                rememberedCardId_[r] = row.cards[0].id;
        } else if (anchorIt != shelfAnchors_.end()) {
            const ShelfAnchor& anchor = anchorIt->second;
            const int anchorIndex = findNew(anchor.anchorId);
            if (anchorIndex >= 0) {
                start = anchorIndex - anchor.anchorSlot;
            } else {
                // The anchor itself vanished: walk the shelf's prior order from
                // the old anchor position to the nearest surviving item, then
                // anchor the new viewport on that stable ID.
                int oldRow = -1;
                for (int i = 0; i < (int)oldRowKeys.size(); ++i)
                    if (oldRowKeys[i] == key) {
                        oldRow = i;
                        break;
                    }
                bool found = false;
                if (oldRow >= 0 && oldRow < (int)oldCardOrder.size()) {
                    const std::vector<std::string>& prior = oldCardOrder[oldRow];
                    int oldAnchor = -1;
                    for (int i = 0; i < (int)prior.size(); ++i)
                        if (prior[i] == anchor.anchorId) {
                            oldAnchor = i;
                            break;
                        }
                    if (oldAnchor < 0)
                        oldAnchor = std::clamp(anchor.windowStart, 0,
                                               std::max(0, (int)prior.size() - 1));
                    for (int i = oldAnchor; i < (int)prior.size() && !found; ++i) {
                        const int next = findNew(prior[i]);
                        if (next >= 0) {
                            start = next;
                            found = true;
                        }
                    }
                    for (int i = oldAnchor - 1; i >= 0 && !found; --i) {
                        const int next = findNew(prior[i]);
                        if (next >= 0) {
                            start = next;
                            found = true;
                        }
                    }
                }
                if (!found)
                    start = std::clamp(anchor.windowStart, 0,
                                       std::max(0, (int)row.cards.size() - 1));
            }
            // Restore the remembered card for vertical navigation by identity.
            if (!anchor.lastItemId.empty() && findNew(anchor.lastItemId) >= 0)
                rememberedCardId_[r] = anchor.lastItemId;
        }
        windowStart_[r] = std::clamp(start, 0, std::max(0, (int)row.cards.size() - visible));
    }
    // The reconciled focus is authoritative; make sure its card is presented
    // inside that shelf's restored window without jumping an unchanged shelf.
    if (!focusAdd_ && focusedRowIndex_ >= 0 && focusedRowIndex_ < (int)rows_.size()) {
        const HomeRow& row = rows_[focusedRowIndex_];
        const int visible = visibleCardsFor(row.thumbnail);
        int start = windowStart_[focusedRowIndex_];
        if (focusedCardIndex_ < start) start = focusedCardIndex_;
        if (focusedCardIndex_ >= start + visible) start = focusedCardIndex_ - visible + 1;
        windowStart_[focusedRowIndex_] =
            std::clamp(start, 0, std::max(0, (int)row.cards.size() - visible));
    }
}

std::vector<std::string> HomeScreen::visibleRailIds() const {
    std::vector<std::string> rails;
    rails.reserve(rows_.size());
    for (int r = 0; r < (int)rows_.size(); ++r) rails.push_back(railId(r));
    return rails;
}

std::string HomeScreen::previewRowTitle() const {
    if (!hasPreview_) return {};
    for (const HomeRow& row : rows_) {
        bool match = false;
        switch (row.kind) {
            case HomeRowKind::ContinueWatching: match = previewRowId_ == "cw"; break;
            case HomeRowKind::RecentlyAdded: match = previewRowId_ == "ra"; break;
            case HomeRowKind::Ether: match = previewRowId_ == "ether:" + row.sectionId; break;
        }
        if (match) return row.title;
    }
    return {};
}

FocusPose HomeScreen::pose(std::string_view id, FrameTime now) const {
    if (theme::reducedMotion()) return FocusPose{};
    FocusPose pose = animator_.pose(id, now);
    constexpr float kAnimatorFocusScale = 1.07f;
    const float t = (pose.scale - 1.0f) / (kAnimatorFocusScale - 1.0f);
    pose.scale = 1.0f + std::clamp(t, 0.0f, 1.15f) * (theme::kFocusScale - 1.0f);
    if (rowGlideActive_ && id == "home-rows") {
        constexpr float kRowGlideMs = 240.0f;
        const float elapsed =
            std::chrono::duration<float, std::milli>(now - rowGlideStart_).count();
        if (elapsed < kRowGlideMs) {
            const float u = 1.0f - std::clamp(elapsed / kRowGlideMs, 0.0f, 1.0f);
            pose.offsetY += rowGlideFromY_ * (u * u * u * u * u);
        }
    }
    if (stripGlideActive_ && id == stripGlideId_) {
        constexpr float kStripGlideMs = 200.0f;
        const float elapsed =
            std::chrono::duration<float, std::milli>(now - stripGlideStart_).count();
        if (elapsed < kStripGlideMs) {
            const float u = 1.0f - std::clamp(elapsed / kStripGlideMs, 0.0f, 1.0f);
            pose.offsetX += stripGlideFromX_ * (u * u * u * u * u);
        }
    }
    return pose;
}

int HomeScreen::visibleCards(int railIndex) { return visibleCardsFor(railIndex == 0); }

int HomeScreen::visibleCardsFor(bool thumbnail) {
    constexpr int kContentWidth = theme::kCanvasWidth - 2 * theme::kSafeMargin;
    return std::max(1, (kContentWidth + theme::kHomeCardGap) /
                           (cardWidthFor(thumbnail) + theme::kHomeCardGap));
}

std::string HomeScreen::railId(int rowIndex) const {
    const HomeRow& row = rows_[rowIndex];
    switch (row.kind) {
        case HomeRowKind::ContinueWatching: return "home-cw-rail";
        case HomeRowKind::RecentlyAdded: return "home-ra-rail";
        case HomeRowKind::Ether: return "home-ether-rail-" + row.sectionId;
    }
    return "home-ether-rail";
}

std::string HomeScreen::titleId(int rowIndex) const {
    const HomeRow& row = rows_[rowIndex];
    switch (row.kind) {
        case HomeRowKind::ContinueWatching: return "home-cw-title";
        case HomeRowKind::RecentlyAdded: return "home-ra-title";
        case HomeRowKind::Ether: return "home-ether-title-" + row.sectionId;
    }
    return "home-ether-title";
}

std::string HomeScreen::cardsId(int rowIndex) const {
    const HomeRow& row = rows_[rowIndex];
    switch (row.kind) {
        case HomeRowKind::ContinueWatching: return "home-cw-cards";
        case HomeRowKind::RecentlyAdded: return "home-ra-cards";
        case HomeRowKind::Ether: return "home-ether-cards-" + row.sectionId;
    }
    return "home-ether-cards";
}

std::string HomeScreen::cardElementId(int rowIndex, int cardIndex) const {
    const HomeRow& row = rows_[rowIndex];
    switch (row.kind) {
        case HomeRowKind::ContinueWatching:
            return std::string(kCwPrefix) + std::to_string(cardIndex);
        case HomeRowKind::RecentlyAdded:
            return std::string(kRaPrefix) + std::to_string(cardIndex);
        case HomeRowKind::Ether: {
            int sectionIndex = 0;
            for (int r = 0; r < rowIndex; ++r)
                if (rows_[r].kind == HomeRowKind::Ether) ++sectionIndex;
            return std::string(kEtherPrefix) + std::to_string(sectionIndex) + "-" +
                   std::to_string(cardIndex);
        }
    }
    return {};
}

HomeScreen::Position HomeScreen::position() const {
    return Position{focusedRowIndex_, focusedCardIndex_};
}

HomeScreen::Position HomeScreen::step(Position from, RemoteKey key) const {
    if (from.row < 0) {
        if (key == RemoteKey::Up) return from; // handled as TopBar by caller
        if (key == RemoteKey::Down && !rows_.empty()) return {0, 0};
        return from;
    }
    const HomeRow& row = rows_[from.row];
    switch (key) {
        case RemoteKey::Left:
            return from.index > 0 ? Position{from.row, from.index - 1} : from;
        case RemoteKey::Right:
            return from.index + 1 < (int)row.cards.size()
                       ? Position{from.row, from.index + 1}
                       : from;
        case RemoteKey::Up:
            if (from.row <= 0) return from;
            {
                const int targetRow = from.row - 1;
                int index = from.index;
                const std::string& remembered = rememberedCardId_[targetRow];
                if (!remembered.empty()) {
                    const auto& cards = rows_[targetRow].cards;
                    for (int c = 0; c < (int)cards.size(); ++c)
                        if (cards[c].id == remembered) {
                            index = c;
                            return {targetRow, index};
                        }
                }
                return {targetRow, std::clamp(index, 0,
                                              std::max(0, (int)rows_[targetRow].cards.size() - 1))};
            }
        case RemoteKey::Down:
            if (from.row + 1 >= (int)rows_.size()) return from;
            {
                const int targetRow = from.row + 1;
                int index = from.index;
                const std::string& remembered = rememberedCardId_[targetRow];
                if (!remembered.empty()) {
                    const auto& cards = rows_[targetRow].cards;
                    for (int c = 0; c < (int)cards.size(); ++c)
                        if (cards[c].id == remembered) {
                            index = c;
                            return {targetRow, index};
                        }
                }
                return {targetRow, std::clamp(index, 0,
                                              std::max(0, (int)rows_[targetRow].cards.size() - 1))};
            }
        default:
            return from;
    }
}

const HomeCard* HomeScreen::focusedCard() const {
    if (focusAdd_ || focusedRowIndex_ < 0 || focusedRowIndex_ >= (int)rows_.size()) return nullptr;
    const HomeRow& row = rows_[focusedRowIndex_];
    if (focusedCardIndex_ < 0 || focusedCardIndex_ >= (int)row.cards.size()) return nullptr;
    return &row.cards[focusedCardIndex_];
}

std::vector<HomeScreen::PrefetchTarget> HomeScreen::prefetchTargets() const {
    std::vector<PrefetchTarget> out;
    if (rows_.empty()) return out;
    const int r = std::clamp(focusedRowIndex_, 0, (int)rows_.size() - 1);
    const HomeRow& cur = rows_[r];
    const auto cardArt = [](const HomeRow& row, const HomeCard& c) -> const std::string& {
        if (row.thumbnail) {
            if (!c.stillUrl.empty()) return c.stillUrl;
            if (!c.backdropUrl.empty()) return c.backdropUrl;
            return c.posterUrl;
        }
        return c.posterUrl;
    };
    const auto heroArt = [](const HomeCard& c) -> const std::string& {
        return c.backdropUrl.empty() ? c.stillUrl : c.backdropUrl;
    };
    auto add = [&](const std::string& url, bool hero) {
        if (!url.empty()) out.push_back({url, hero});
    };

    // 1. Immediate adjacent hero backdrops & title logos in the focused row
    // (instant crossfade + crisp logo swap on Right/Left).
    const int fc = std::clamp(focusedCardIndex_, 0, std::max(0, (int)cur.cards.size() - 1));
    if (fc < (int)cur.cards.size()) add(cur.cards[fc].logoUrl, false);
    for (int delta : {1, -1, 2}) {
        const int idx = fc + delta;
        if (idx >= 0 && idx < (int)cur.cards.size()) {
            add(heroArt(cur.cards[idx]), true);
            add(cur.cards[idx].logoUrl, false);
        }
    }

    // 2. Off-screen cards ahead (and just behind) in the focused row.
    const int visible = visibleCardsFor(cur.thumbnail);
    const int start = (r < (int)windowStart_.size()) ? windowStart_[r] : 0;
    const int end = std::min((int)cur.cards.size(), start + visible);
    for (int i = end; i < std::min((int)cur.cards.size(), end + 8); ++i)
        add(cardArt(cur, cur.cards[i]), false);
    for (int i = std::max(0, start - 2); i < start; ++i)
        add(cardArt(cur, cur.cards[i]), false);

    // 3. Next 2 shelves below (and 1 shelf above): posters + landing card's hero.
    for (int dr : {1, 2, -1}) {
        const int nr = r + dr;
        if (nr < 0 || nr >= (int)rows_.size()) continue;
        const HomeRow& row = rows_[nr];
        const int nStart = (nr < (int)windowStart_.size()) ? windowStart_[nr] : 0;
        const int nEnd = std::min((int)row.cards.size(), nStart + visibleCardsFor(row.thumbnail) + 2);
        if (nStart < (int)row.cards.size()) add(heroArt(row.cards[nStart]), true);
        for (int i = nStart; i < nEnd; ++i) add(cardArt(row, row.cards[i]), false);
    }
    return out;
}

const HomeCard* HomeScreen::previewCard() const {
    if (!hasPreview_) return nullptr;
    for (const HomeRow& row : rows_) {
        bool match = false;
        switch (row.kind) {
            case HomeRowKind::ContinueWatching: match = previewRowId_ == "cw"; break;
            case HomeRowKind::RecentlyAdded: match = previewRowId_ == "ra"; break;
            case HomeRowKind::Ether: match = previewRowId_ == "ether:" + row.sectionId; break;
        }
        if (!match) continue;
        for (const HomeCard& card : row.cards)
            if (card.id == previewCardId_) return &card;
    }
    return nullptr;
}

HomeScreen::FocusSnapshot HomeScreen::snapshotFocus() const {
    FocusSnapshot snapshot;
    snapshot.add = focusAdd_;
    snapshot.rowId = focusRowId_;
    snapshot.cardId = focusCardId_;
    snapshot.rowIndex = focusedRowIndex_;
    snapshot.cardIndex = focusedCardIndex_;
    return snapshot;
}

Element HomeScreen::marqueeElement() const {
    Element marquee;
    marquee.id = "home-marquee";
    marquee.type = ElementType::Container;
    marquee.focusable = false;
    marquee.style.flow = Flow::Column;
    marquee.style.height = AxisSize{kMarqueeHeight};
    marquee.style.padding = Insets{0, 0, 0, theme::largeText() ? 22 : 42};
    marquee.style.gap = 0;
    marquee.style.clipChildren = true;

    if (!model_.etherStatus.empty()) {
        Element status = label("home-ether-status", model_.etherStatus, 16, TextRole::Caption,
                               false, 1, 20);
        status.style.width = AxisSize{theme::kMarqueeContentWidth};
        status.style.text.color = theme::textMuted();
        status.style.text.hidden = model_.etherStatus.starts_with("Ether: loaded") ||
                                   model_.etherStatus.starts_with("Ether: loading") ||
                                   model_.etherStatus.starts_with("Ether: not configured");
        marquee.children.push_back(std::move(status));
    }
    if (!model_.etherSaveStatus.empty()) {
        Element saveStatus = label("home-ether-save-status", model_.etherSaveStatus, 14,
                                   TextRole::Caption, false, 1, 18);
        saveStatus.style.width = AxisSize{theme::kMarqueeContentWidth};
        saveStatus.style.text.color = theme::textMuted();
        marquee.children.push_back(std::move(saveStatus));
    }
    const bool waiting = rows_.empty() &&
        (model_.homeStatus.starts_with("Loading") || model_.etherStatus.starts_with("Ether: loading"));
    if (!model_.homeStatus.empty() && !waiting) {
        Element homeStatus = label("home-status", model_.homeStatus, theme::typeScale(20));
        if (model_.homeStatus.starts_with("Resuming")) homeStatus.displayText = "Resuming";
        if (model_.homeStatus.starts_with("Resolving")) homeStatus.displayText = "Preparing";
        homeStatus.style.width = AxisSize{theme::kMarqueeContentWidth};
        marquee.children.push_back(std::move(homeStatus));
    }

    Element spacer;
    spacer.id = std::string(kMarqueeEmptySpacerId);
    marquee.children.push_back(std::move(spacer));

    const HomeCard* card = previewCard();
    const std::string eyebrow = card ? upperAscii(previewRowTitle()) : std::string();
    const std::string second = card ? cardSecondLine(*card) : std::string();
    const std::string meta = card ? marqueeMeta(*card, second) : std::string();

    if (card) {
        Element eyebrowRow;
        eyebrowRow.id = "home-marquee-eyebrow-row";
        // The shelf heading already identifies the collection.
        eyebrowRow.style.visible = false;
        eyebrowRow.style.flow = Flow::Row;
        eyebrowRow.style.height = AxisSize{theme::typeScale(28)};
        eyebrowRow.style.gap = 12;

        Element tickWrap;
        tickWrap.id = "home-marquee-tick-wrap";
        tickWrap.style.flow = Flow::Column;
        tickWrap.style.width = AxisSize{theme::kMarqueeTickWidth};
        tickWrap.style.height = AxisSize{theme::typeScale(28)};
        tickWrap.style.padding = Insets{0, (theme::typeScale(28) - theme::kMarqueeTickHeight) / 2 + 1, 0, 0};
        Element tick;
        tick.id = "home-marquee-tick";
        tick.type = ElementType::Container;
        tick.style.width = AxisSize{theme::kMarqueeTickWidth};
        tick.style.height = AxisSize{theme::kMarqueeTickHeight};
        tick.style.radius = 2;
        tick.style.background = theme::kAccent;
        tickWrap.children.push_back(std::move(tick));
        eyebrowRow.children.push_back(std::move(tickWrap));

        Element eyebrowLabel = label("home-marquee-eyebrow", eyebrow,
                                     17, TextRole::Caption, false, 1, 28);
        eyebrowLabel.style.text = theme::weightedStyle(TextRole::Caption, FontWeight::Bold, 17);
        eyebrowLabel.style.text.letterSpacingPx = 2;
        eyebrowLabel.style.text.color = Rgb{188, 206, 232};
        eyebrowLabel.style.width = AxisSize{theme::kMarqueeContentWidth - 40};
        eyebrowRow.children.push_back(std::move(eyebrowLabel));
        marquee.children.push_back(std::move(eyebrowRow));
    } else {
        Element tick;
        tick.id = "home-marquee-tick";
        tick.type = ElementType::Container;
        tick.style.width = AxisSize{0};
        tick.style.height = AxisSize{0};
        marquee.children.push_back(std::move(tick));
        Element eyebrowLabel = label("home-marquee-eyebrow", {}, 15, TextRole::Caption, false, 1, 0);
        marquee.children.push_back(std::move(eyebrowLabel));
    }

    if (!card && rows_.empty()) {
        auto welcome = label("home-welcome",
                             model_.homeStatus.starts_with("Loading collection") ? "Collections" :
                             model_.homeStatus.starts_with("Loading librar") ? "Libraries" : "Your library", 72, TextRole::Title, false, 1, 92);
        welcome.style.text = theme::weightedStyle(TextRole::Title, FontWeight::ExtraBold, 72);
        marquee.children.push_back(std::move(welcome));
    }

    const bool hasLogo = card && !card->logoUrl.empty();
    const bool longTitle = card && card->title.size() > (theme::largeText() ? 14 : 20);
    const bool wraps = card && card->title.size() > (theme::largeText() ? 21 : 29);
    Element title = label("home-marquee-title", card ? card->title : std::string(),
                          longTitle ? 54 : 84, TextRole::Title,
                          longTitle, longTitle ? 2 : 1);
    title.style.text = theme::weightedStyle(TextRole::Title, FontWeight::ExtraBold,
                                            longTitle ? 54 : 84, longTitle, longTitle ? 2 : 1);
    title.style.text.color = theme::kTextPrimary;
    if (hasLogo) {
        title.style.decoration = Decoration::Logo;
        title.style.artwork = card->logoUrl;
        title.style.height = AxisSize{theme::typeScale(108)};
    } else {
        title.style.height = AxisSize{card ? theme::typeScale(wraps ? 132 : longTitle ? 76 : 108) : 0};
    }
    title.style.width = AxisSize{theme::kMarqueeContentWidth};
    marquee.children.push_back(std::move(title));

    // Apple TV metadata row: subtle glass badge chips + ratings pills + crisp year/runtime line
    Element metaRow;
    metaRow.id = "home-marquee-meta-row";
    metaRow.style.flow = Flow::Row;
    metaRow.style.gap = 10;
    const bool hasRatings = card && !card->ratings.empty();
    const bool hasMetaRow = !meta.empty() || (card && !card->badge.empty()) || hasRatings;
    metaRow.style.height = AxisSize{hasMetaRow ? theme::typeScale(40) : 0};
    metaRow.style.padding = Insets{0, 6, 0, 4};

    int chipsUsedW = 0;
    if (card && !card->badge.empty()) {
        Element chip;
        chip.id = "home-marquee-badge-chip";
        chip.type = ElementType::Label;
        chip.text = upperAscii(card->badge);
        chip.style.centered = true;
        const int cw = std::max(54, int(card->badge.size()) * 11 + 22);
        chip.style.width = AxisSize{cw};
        chip.style.height = AxisSize{theme::typeScale(28)};
        chip.style.radius = 6;
        chip.style.background = Rgb{32, 35, 46};
        chip.style.opacity = 210;
        chip.style.borderColor = Rgb{255, 255, 255};
        chip.style.borderAlpha = 52;
        chip.style.borderWidth = 1;
        chip.style.text = theme::weightedStyle(TextRole::Caption, FontWeight::Bold, 13);
        chip.style.text.letterSpacingPx = 1;
        chip.style.text.color = Rgb{236, 240, 248};
        metaRow.children.push_back(std::move(chip));
        chipsUsedW += cw + 10;
    }

    if (hasRatings) {
        const std::size_t n = std::min<std::size_t>(card->ratings.size(), 3);
        for (std::size_t ri = 0; ri < n; ++ri) {
            const RatingChip& rc = card->ratings[ri];
            Element pill;
            pill.id = "home-marquee-rating-" + std::to_string(ri);
            pill.type = ElementType::Label;
            pill.text = rc.label;
            pill.style.centered = true;
            const int pw = std::max(72, int(rc.label.size()) * 9 + 24);
            pill.style.width = AxisSize{pw};
            pill.style.height = AxisSize{theme::typeScale(28)};
            pill.style.radius = 7;
            pill.style.opacity = 224;
            pill.style.borderWidth = 1;
            pill.style.text = theme::weightedStyle(TextRole::Caption, FontWeight::Bold, 14);
            if (rc.source == "imdb") {
                pill.style.background = Rgb{46, 38, 18};
                pill.style.borderColor = Rgb{245, 197, 24};
                pill.style.borderAlpha = 130;
                pill.style.text.color = Rgb{252, 216, 78};
            } else if (rc.source == "rt_critic") {
                const bool fresh = rc.score >= 60;
                pill.style.background = fresh ? Rgb{52, 22, 24} : Rgb{38, 42, 34};
                pill.style.borderColor = fresh ? Rgb{242, 78, 78} : Rgb{156, 178, 132};
                pill.style.borderAlpha = 128;
                pill.style.text.color = fresh ? Rgb{255, 152, 146} : Rgb{198, 216, 176};
            } else if (rc.source == "mal" || rc.source == "anilist") {
                pill.style.background = Rgb{20, 34, 56};
                pill.style.borderColor = Rgb{96, 165, 250};
                pill.style.borderAlpha = 128;
                pill.style.text.color = Rgb{164, 212, 255};
            } else if (rc.source == "rt_audience") {
                pill.style.background = Rgb{46, 34, 20};
                pill.style.borderColor = Rgb{251, 191, 36};
                pill.style.borderAlpha = 104;
                pill.style.text.color = Rgb{252, 218, 134};
            } else {
                pill.style.background = Rgb{28, 34, 46};
                pill.style.borderColor = Rgb{148, 163, 184};
                pill.style.borderAlpha = 92;
                pill.style.text.color = Rgb{220, 228, 242};
            }
            metaRow.children.push_back(std::move(pill));
            chipsUsedW += pw + 10;
        }
    }

    Element metaLabel = label("home-marquee-meta", meta, 19, TextRole::Caption, false, 1, 30);
    metaLabel.style.text = theme::weightedStyle(TextRole::Caption, FontWeight::SemiBold, 21);
    metaLabel.style.text.color = Rgb{210, 214, 224};
    metaLabel.style.width = AxisSize{std::max(180, theme::kMarqueeContentWidth - chipsUsedW)};
    metaRow.children.push_back(std::move(metaLabel));
    marquee.children.push_back(std::move(metaRow));

    const std::string synopsis =
        card ? card->overview
             : waiting ? "Loading…"
             : (rows_.empty() && model_.homeStatus.empty() ? std::string(strings::kHomeEmpty) : std::string());
    Element synopsisLabel = label("home-marquee-synopsis", synopsis,
                                  21, TextRole::Body, true, 2, 58);
    if (waiting) synopsisLabel.displayText = "Loading";
    synopsisLabel.style.text = theme::weightedStyle(TextRole::Body, FontWeight::Regular, 21, true, 2);
    synopsisLabel.style.text.color = Rgb{211, 215, 225};
    synopsisLabel.style.height = AxisSize{synopsis.empty() ? 0 : theme::typeScale(60)};
    synopsisLabel.style.width = AxisSize{740};
    marquee.children.push_back(std::move(synopsisLabel));
    return marquee;
}

Element HomeScreen::cardElement(int rowIndex, int cardIndex, const HomeCard& card) const {
    const HomeRow& row = rows_[rowIndex];
    const int width = cardWidthFor(row.thumbnail);
    const int height = cardHeightFor(row.thumbnail);
    const std::string id = cardElementId(rowIndex, cardIndex);

    Element slot;
    slot.type = ElementType::Button;
    slot.id = id;
    slot.text = card.title;
    slot.focusable = true;
    slot.style.width = AxisSize{width};
    slot.style.height = AxisSize{height};
    slot.style.flow = Flow::Column;
    slot.style.padding = Insets{kProgressInsetX, 0, kProgressInsetX, kProgressInsetY};
    slot.style.gap = 0;
    slot.style.background = theme::surfaceRaised();
    slot.style.decoration = Decoration::Cover;
    slot.style.artwork = row.thumbnail
                             ? (!card.stillUrl.empty()
                                    ? card.stillUrl
                                    : (!card.backdropUrl.empty() ? card.backdropUrl : card.posterUrl))
                             : card.posterUrl;
    // The title is already drawn once in the caption below; a no-art card must
    // not repeat it over the empty poster-surface placeholder.
    slot.style.text = theme::roleStyle(TextRole::Caption, theme::kTextCaption);
    slot.style.text.hidden = true;

    if (!card.badge.empty()) {
        Element badgeRow;
        badgeRow.id = id + "-badge-wrap";
        badgeRow.style.padding = Insets{0, 10, 0, 0};
        badgeRow.style.height = AxisSize{34};
        Element badge = label(id + "-badge", upperAscii(card.badge), 13, TextRole::Caption, false, 1, 24);
        badge.style.centered = true;
        badge.style.width = AxisSize{std::min(width - 20, std::max(48, int(card.badge.size()) * 9 + 18))};
        badge.style.radius = 6;
        badge.style.background = Rgb{14, 16, 22};
        badge.style.opacity = 210;
        badge.style.borderColor = Rgb{255, 255, 255};
        badge.style.borderAlpha = 44;
        badge.style.borderWidth = 1;
        badge.style.text = theme::weightedStyle(TextRole::Caption, FontWeight::Bold, 13);
        badge.style.text.color = Rgb{240, 243, 250};
        badgeRow.children.push_back(std::move(badge));
        slot.children.push_back(std::move(badgeRow));
    }
    if (card.progressFraction) {
        Element spacer;
        spacer.id = id + "-spacer";
        slot.children.push_back(std::move(spacer));
        const float fraction = std::clamp(*card.progressFraction, 0.0f, 1.0f);
        const int usable = std::max(0, width - 2 * kProgressInsetX);
        // High-contrast floating glass capsule track + crisp warm-white filled pill
        constexpr int kProgH = theme::kHomeProgressHeight;
        Element track;
        track.id = id + "-progress-track";
        track.style.width = AxisSize{usable};
        track.style.height = AxisSize{kProgH};
        track.style.radius = 4;
        track.style.background = Rgb{53, 56, 65};
        track.style.opacity = 228;
        track.style.borderColor = Rgb{255, 255, 255};
        track.style.borderAlpha = 90;
        track.style.borderWidth = 1;
        track.style.flow = Flow::Row;
        Element bar;
        bar.id = id + "-progress";
        const int barWidth = static_cast<int>(std::lround(fraction * usable));
        bar.style.width = AxisSize{fraction > 0.0f ? std::max(5, barWidth) : 0};
        bar.style.height = AxisSize{kProgH};
        bar.style.radius = 4;
        bar.style.background = theme::progress();
        track.children.push_back(std::move(bar));
        slot.children.push_back(std::move(track));
    }

    Element column;
    column.id = id + "-col";
    column.style.flow = Flow::Column;
    column.style.gap = 0;
    column.style.width = AxisSize{width};
    column.style.height = AxisSize{stripHeightFor(row.thumbnail)};
    column.children.push_back(std::move(slot));

    const bool isFocusedCard =
        !focusAdd_ && rowIndex == focusedRowIndex_ && cardIndex == focusedCardIndex_;
    Element caption;
    caption.id = id + "-caption";
    caption.style.flow = Flow::Column;
    caption.style.height = AxisSize{captionHeight()};
    caption.style.padding = Insets{0, theme::kHomeCaptionGap, 0, 0};
    caption.style.gap = theme::kHomeCaptionLineGap;
    Element capTitle = label(id + "-title", card.title, 21, TextRole::Caption, false, 1,
                             theme::kHomeCaptionTitleSize);
    capTitle.style.text = theme::weightedStyle(TextRole::Caption, FontWeight::SemiBold, 21);
    capTitle.style.text.color = isFocusedCard ? theme::kTextPrimary : Rgb{188, 194, 208};
    caption.children.push_back(std::move(capTitle));
    const std::string second = cardSecondLine(card);
    if (!second.empty()) {
        Element sub = label(id + "-subtitle", second, 17, TextRole::Caption, false, 1,
                            theme::kHomeCaptionSubtitleSize);
        sub.style.text = theme::weightedStyle(TextRole::Caption, FontWeight::Regular, 17);
        sub.style.text.color = isFocusedCard ? Rgb{186, 194, 210} : theme::textMuted();
        caption.children.push_back(std::move(sub));
    }
    column.children.push_back(std::move(caption));
    return column;
}

void HomeScreen::build() {
    root_ = Element{};
    root_.id = "home-root";
    root_.style.decoration = Decoration::Hero;
    if (const auto* card = previewCard()) {
        root_.style.artwork = card->backdropUrl.empty() ? card->stillUrl : card->backdropUrl;
        root_.text = card->title;
        root_.style.text.hidden = true;
    }
    root_.style.flow = Flow::Column;
    root_.style.padding = Insets{kSafeX, kTopPad, kSafeX, 0};
    root_.style.gap = 0;

    Element slot;
    slot.id = std::string(kTopBarSlotId);
    slot.style.flow = Flow::Row;
    slot.style.height = AxisSize{theme::kHomeTopBarSlotHeight};
    slot.style.padding = Insets{0, theme::kTopBarInsetTop, 0, 0};
    slot.style.gap = 0;
    root_.children.push_back(std::move(slot));

    root_.children.push_back(marqueeElement());

    Element rows;
    rows.id = "home-rows";
    rows.style.flow = Flow::Column;
    rows.style.height = AxisSize{kRowsBandHeight};
    rows.style.gap = kRowGap;
    rows.style.clipChildren = false;

    graph_ = FocusGraph{};
    if (rows_.empty()) {
        Element add;
        add.type = ElementType::Button;
        add.id = std::string(kAddCardId);
        add.text = std::string(strings::kAddSource);
        add.displayText = std::string(strings::kAddSourceShort);
        add.focusable = true;
        add.style.width = AxisSize{theme::largeText() ? 304 : 260};
        add.style.centered = true;
        add.style.decoration = Decoration::Glass;
        add.style.icon = IconKind::Plus;
        add.style.iconSize = 22;
        add.style.height = AxisSize{64};
        add.style.background = theme::surfaceRaised();
        add.style.text = theme::weightedStyle(TextRole::Control, FontWeight::SemiBold, 24);
        rows.children.push_back(std::move(add));
        graph_.landingOrder.push_back(std::string(kAddCardId));
    } else {
        const int focusedRow = std::clamp(focusedRowIndex_, 0, (int)rows_.size() - 1);
        if (focusedCardIndex_ >= 0 && focusedRow < (int)rows_.size() &&
            focusedCardIndex_ < (int)rows_[focusedRow].cards.size()) {
            rememberedCardId_[focusedRow] = rows_[focusedRow].cards[focusedCardIndex_].id;
        }
        const HomeRow& row = rows_[focusedRow];
        const int visible = visibleCardsFor(row.thumbnail);
        const int count = (int)row.cards.size();
        windowStart_[focusedRow] =
            windowFor(windowStart_[focusedRow], focusedCardIndex_, count, visible);

        Element rowBox;
        rowBox.id = railId(focusedRow);
        rowBox.style.flow = Flow::Column;
        rowBox.style.gap = theme::kHomeHeaderGap;
        rowBox.style.height = AxisSize{rowHeightFor(row)};

        Element title = label(titleId(focusedRow), row.title, 28,
                              TextRole::Heading, false, 1, theme::kHomeHeaderHeight);
        title.style.text = theme::weightedStyle(TextRole::Heading, FontWeight::Bold, 28);
        title.style.text.color = theme::kTextPrimary;
        rowBox.children.push_back(std::move(title));

        Element strip;
        strip.id = cardsId(focusedRow);
        strip.style.flow = Flow::Row;
        strip.style.gap = theme::kHomeCardGap;
        strip.style.height = AxisSize{stripHeightFor(row.thumbnail)};
        strip.style.clipChildren = false;

        const int start = std::clamp(windowStart_[focusedRow], 0, std::max(0, count - 1));
        const int end = std::min(count, start + visible);
        for (int i = start; i < end; ++i) {
            const std::string id = cardElementId(focusedRow, i);
            strip.children.push_back(cardElement(focusedRow, i, row.cards[i]));
            graph_.landingOrder.push_back(id);
            Neighbors neighbors;
            if (i > 0) neighbors.left = cardElementId(focusedRow, i - 1);
            if (i + 1 < count) neighbors.right = cardElementId(focusedRow, i + 1);
            graph_.neighbors[id] = std::move(neighbors);
        }
        // Render one non-focusable right-edge peek card so horizontal shelf
        // glides pull the incoming poster smoothly onto screen instead of popping.
        if (end < count) {
            Element peekCol = cardElement(focusedRow, end, row.cards[end]);
            peekCol.id += "-edge-peek";
            if (!peekCol.children.empty()) {
                peekCol.children.front().id += "-edge-peek";
                peekCol.children.front().focusable = false;
            }
            strip.children.push_back(std::move(peekCol));
        }
        rowBox.children.push_back(std::move(strip));
        rows.children.push_back(std::move(rowBox));

        // Preview the next shelf without exposing off-screen activation targets.
        for (int r = focusedRow + 1; r < (int)rows_.size() &&
             rowHeightFor(row) + kRowGap + theme::kHomeHeaderHeight < kRowsBandHeight; ++r) {
            Element peek;
            peek.id = railId(r);
            peek.style.flow = Flow::Column;
            peek.style.height = AxisSize{rowHeightFor(rows_[r])};
            peek.style.gap = theme::kHomeHeaderGap;
            Element peekTitle = label(titleId(r), rows_[r].title, 26,
                                        TextRole::Heading, false, 1, theme::kHomeHeaderHeight);
            peekTitle.style.text = theme::weightedStyle(TextRole::Heading, FontWeight::Bold, 26);
            peekTitle.style.text.color = Rgb{225, 228, 236};
            peek.children.push_back(std::move(peekTitle));
            Element preview;
            preview.id = cardsId(r) + "-peek";
            preview.style.flow = Flow::Row;
            preview.style.gap = theme::kHomeCardGap;
            const auto& next = rows_[r];
            const int last = std::min(int(next.cards.size()), windowStart_[r] + visibleCardsFor(next.thumbnail));
            for (int i = windowStart_[r]; i < last; ++i) {
                auto column = cardElement(r,i,next.cards[i]);
                auto tile = std::move(column.children.front());
                tile.id += "-peek";
                tile.focusable = false;
                tile.children.clear();
                preview.children.push_back(std::move(tile));
            }
            peek.children.push_back(std::move(preview));
            rows.children.push_back(std::move(peek));
            break;
        }
    }

    root_.children.push_back(std::move(rows));
    if (!rows_.empty() && !focusAdd_ && focusedRowIndex_ >= 0 &&
        focusedRowIndex_ < (int)rows_.size())
        recordShelfAnchor(focusedRowIndex_);
    solveLayout(root_, LayoutConstraints{1920, 1080});
    focus_.restore(root_, graph_, focusedElementId_);
}

void HomeScreen::applyPosition(Position target) {
    if (target.row < 0) {
        focusAdd_ = true;
        focusRowId_.clear();
        focusCardId_.clear();
        focusedRowIndex_ = -1;
        focusedCardIndex_ = -1;
        focusedElementId_ = std::string(kAddCardId);
        return;
    }
    const int row = std::clamp(target.row, 0, (int)rows_.size() - 1);
    const int card = std::clamp(target.index, 0, (int)rows_[row].cards.size() - 1);
    focusAdd_ = false;
    focusedRowIndex_ = row;
    focusedCardIndex_ = card;
    focusRowId_ = focusRowKey(row);
    focusCardId_ = rows_[row].cards[card].id;
    focusedElementId_ = cardElementId(row, card);
    rememberedCardId_[row] = focusCardId_;
    hasPreview_ = true;
    previewRowId_ = focusRowId_;
    previewCardId_ = focusCardId_;
}

HomeScreen::Result HomeScreen::handleKey(RemoteKey key, FrameTime now) {
    switch (key) {
        case RemoteKey::Enter: {
            if (focusAdd_) return {Result::Kind::AddSource, {}};
            const HomeCard* card = focusedCard();
            if (!card || card->id.empty()) return {};
            const bool isCw = focusedRowIndex_ >= 0 &&
                              focusedRowIndex_ < static_cast<int>(rows_.size()) &&
                              (rows_[focusedRowIndex_].kind == HomeRowKind::ContinueWatching ||
                               rows_[focusedRowIndex_].sectionId == "home.continue" ||
                               rows_[focusedRowIndex_].sectionId == "continue_watching" ||
                               rows_[focusedRowIndex_].title == "Continue Watching");
            return {Result::Kind::Open, card->id, card->title, isCw};
        }
        case RemoteKey::LongPress: {
            if (focusAdd_) return {};
            const HomeCard* card = focusedCard();
            if (!card || card->id.empty()) return {};
            const bool isCw = focusedRowIndex_ >= 0 &&
                              focusedRowIndex_ < static_cast<int>(rows_.size()) &&
                              (rows_[focusedRowIndex_].kind == HomeRowKind::ContinueWatching ||
                               rows_[focusedRowIndex_].sectionId == "home.continue" ||
                               rows_[focusedRowIndex_].sectionId == "continue_watching" ||
                               rows_[focusedRowIndex_].title == "Continue Watching");
            return {Result::Kind::ContextMenu, card->id, card->title, isCw};
        }
        case RemoteKey::Back:
            return {Result::Kind::Back, {}};
        case RemoteKey::Up:
            if (focusAdd_ || focusedRowIndex_ <= 0) return {Result::Kind::TopBar, {}};
            break;
        case RemoteKey::Down:
            if (focusAdd_) return {};
            break;
        case RemoteKey::Left:
        case RemoteKey::Right:
            if (focusAdd_) return {};
            break;
        default:
            return {};
    }
    const Position from = position();
    const Position to = step(from, key);
    if (to == from) return {};
    const int oldRow = focusedRowIndex_;
    const int oldWindow =
        (oldRow >= 0 && oldRow < (int)windowStart_.size()) ? windowStart_[oldRow] : 0;
    applyPosition(to);
    build();
    if (!theme::reducedMotion() && oldRow >= 0 && to.row >= 0) {
        if (to.row != oldRow) {
            float curY = 0.0f;
            if (rowGlideActive_) {
                const float el =
                    std::chrono::duration<float, std::milli>(now - rowGlideStart_).count();
                if (el < 240.0f) {
                    const float u = 1.0f - std::clamp(el / 240.0f, 0.0f, 1.0f);
                    curY = rowGlideFromY_ * (u * u * u * u * u);
                }
            }
            const float stepY = to.row > oldRow ? 128.0f : -128.0f;
            rowGlideFromY_ = std::clamp(curY + stepY, -280.0f, 280.0f);
            rowGlideStart_ = now;
            rowGlideActive_ = true;
            stripGlideActive_ = false;
        } else if (to.row < (int)windowStart_.size() && windowStart_[to.row] != oldWindow) {
            const std::string targetStrip = cardsId(to.row);
            float curX = 0.0f;
            if (stripGlideActive_ && stripGlideId_ == targetStrip) {
                const float el =
                    std::chrono::duration<float, std::milli>(now - stripGlideStart_).count();
                if (el < 200.0f) {
                    const float u = 1.0f - std::clamp(el / 200.0f, 0.0f, 1.0f);
                    curX = stripGlideFromX_ * (u * u * u * u * u);
                }
            }
            const int delta = windowStart_[to.row] - oldWindow;
            const int pitch = cardWidthFor(rows_[to.row].thumbnail) + theme::kHomeCardGap;
            stripGlideId_ = targetStrip;
            stripGlideFromX_ = std::clamp(curX + float(delta * pitch), -float(pitch * 3),
                                          float(pitch * 3));
            stripGlideStart_ = now;
            stripGlideActive_ = true;
        }
    }
    if (theme::reducedMotion()) {
        animator_.reset(focusedElementId_);
    } else {
        animator_.retarget(focus_.focusedId(), now);
    }
    return {};
}

} // namespace ui
