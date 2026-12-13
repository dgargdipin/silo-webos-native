#include "player/chapter_navigation.hpp"

#include <algorithm>
#include <cstdio>

namespace player {
namespace {

bool hasName(const std::string& name) {
    return std::any_of(name.begin(), name.end(),
                       [](char c) { return c != ' ' && c != '\t' && c != '\n' && c != '\r'; });
}

// Timestamp plus the container name; the bare timestamp when the name is
// missing or blank (a chapter never shows an empty title).
std::string chapterLabel(int64_t startNs, const std::string& name) {
    const std::string stamp = chapterTimestampLabel(startNs);
    return hasName(name) ? stamp + " - " + name : stamp;
}

} // namespace

std::string chapterTimestampLabel(int64_t positionNs) {
    if (positionNs < 0) positionNs = 0;
    const int64_t totalSeconds = positionNs / 1000000000LL;
    char buf[24];
    std::snprintf(buf, sizeof buf, "%lld:%02lld:%02lld",
                  static_cast<long long>(totalSeconds / 3600),
                  static_cast<long long>(totalSeconds / 60 % 60),
                  static_cast<long long>(totalSeconds % 60));
    return buf;
}

ChapterNavigation::ChapterNavigation(std::vector<Chapter> chapters, int64_t durationNs)
    : durationNs_(durationNs > 0 ? durationNs : 0) {
    // Container order is not guaranteed, and the dedupe below needs neighbours
    // in start order.
    std::stable_sort(chapters.begin(), chapters.end(),
                     [](const Chapter& a, const Chapter& b) { return a.startNs < b.startNs; });
    for (const Chapter& chapter : chapters) {
        int64_t start = std::max<int64_t>(0, chapter.startNs);
        if (durationNs_ > 0) start = std::min(start, durationNs_);
        if (!entries_.empty() && entries_.back().startNs == start) {
            // Same start is one chapter: a container duplicate, or a
            // zero-length chapter collapsing onto its neighbour. A real name
            // beats the timestamp fallback the first twin may carry.
            if (entries_.back().label == chapterTimestampLabel(start))
                entries_.back().label = chapterLabel(start, chapter.name);
            continue;
        }
        ChapterEntry entry;
        entry.startNs = start;
        entry.label = chapterLabel(start, chapter.name);
        entries_.push_back(std::move(entry));
    }
}

int ChapterNavigation::currentIndex(int64_t positionNs) const {
    int found = -1;
    for (int i = 0; i < count(); ++i) {
        if (entries_[i].startNs > positionNs) break;
        found = i;
    }
    return found;
}

int ChapterNavigation::nextIndex(int64_t positionNs) const {
    const int next = currentIndex(positionNs) + 1;
    return next < count() ? next : -1;
}

int ChapterNavigation::prevIndex(int64_t positionNs) const {
    int found = -1;
    for (int i = 0; i < count(); ++i) {
        if (entries_[i].startNs >= positionNs) break;
        found = i;
    }
    return found;
}

int64_t ChapterNavigation::jumpTarget(int index) const {
    if (index < 0 || index >= count()) return -1;
    const int64_t start = entries_[index].startNs;
    return durationNs_ > 0 ? std::clamp<int64_t>(start, 0, durationNs_) : start;
}

bool ChapterNavigation::isCurrent(int index, int64_t positionNs) const {
    // One answer only: the chapter the position is inside. A landing tolerance
    // on top of that marked two chapters at once, so a position just before a
    // start reported both the chapter it is in and the one it nearly reached.
    return index >= 0 && index == currentIndex(positionNs);
}

} // namespace player
