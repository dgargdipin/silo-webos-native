#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "player/demuxer.hpp"

namespace player {

// "0:05:12" for 5 min 12 s; hours grow without a cap ("10:00:00"). Seconds are
// floored and a negative position clamps to 0, so a clock never runs backwards.
std::string chapterTimestampLabel(int64_t positionNs);

// One chapter prepared for navigation.
struct ChapterEntry {
    int64_t startNs = 0;
    // Timestamp plus the container name ("0:05:12 - Opening"), or only the
    // timestamp when the container has no usable name for the chapter.
    std::string label;
    bool operator==(const ChapterEntry&) const = default;
};

// Chapter maths over one chapter list and the position that was actually
// observed. It performs no I/O, owns no session and never seeks: the caller
// seeks through the ordinary path and feeds back the position it observed
// (spec 2.9 — a landing on an earlier keyframe is reported as observed, never
// as the requested chapter start).
class ChapterNavigation {
public:
    // A seek lands on the keyframe at or before its target, so the observed
    // position can sit before the start the viewer picked. Up to this far
    // earlier still marks that chapter; further back is the earlier chapter,
    // which is what the position honestly says. 10 s covers a typical long-GOP
    // interval; raise it only with a fixture that proves a longer one.
    static constexpr int64_t kLandingToleranceNs = 10'000'000'000LL;

    // durationNs <= 0 means the duration is unknown: starts are not clamped
    // to it. Chapters are sorted by start, clamped into [0, durationNs],
    // deduplicated by start (a name wins over a fallback timestamp label) and
    // labeled here, so every later comparison is index maths.
    ChapterNavigation(std::vector<Chapter> chapters, int64_t durationNs);

    const std::vector<ChapterEntry>& entries() const { return entries_; }
    bool empty() const { return entries_.empty(); }
    int count() const { return static_cast<int>(entries_.size()); }

    // Chapter whose span contains the position; -1 before the first start (and
    // for an empty list).
    int currentIndex(int64_t positionNs) const;
    // First chapter starting after the position, -1 when there is none; never
    // wraps.
    int nextIndex(int64_t positionNs) const;
    // Last chapter starting before the position (so Prev right after landing on
    // a chapter start goes to the chapter before it), -1 before the first;
    // never wraps.
    int prevIndex(int64_t positionNs) const;
    // Start of `index` clamped to [0, durationNs]; -1 when index is not a
    // chapter. This is the requested seek target, not a landing.
    int64_t jumpTarget(int index) const;
    // True when `index` is where the observed position is, or where a seek to
    // that chapter start can still honestly have landed (see
    // kLandingToleranceNs). At most one chapter ahead of currentIndex().
    bool isCurrent(int index, int64_t positionNs) const;

private:
    std::vector<ChapterEntry> entries_;
    int64_t durationNs_ = 0;
};

} // namespace player
