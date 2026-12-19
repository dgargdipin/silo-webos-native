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
    // durationNs <= 0 means the duration is unknown. Chapters are sorted,
    // negative starts are clamped to 0, and starts at or beyond known EOF
    // are omitted. Dedupe by start (a name beats a fallback label) preserves
    // the remaining chapter order and indices.
    ChapterNavigation(std::vector<Chapter> chapters, int64_t durationNs);

    const std::vector<ChapterEntry>& entries() const { return entries_; }
    bool empty() const { return entries_.empty(); }
    int count() const { return static_cast<int>(entries_.size()); }
    // A newly observed shorter duration can remove a suffix without changing
    // the indices, starts or labels in the remaining addressable prefix.
    int countBefore(int64_t observedDurationNs) const;
    ChapterNavigation boundedTo(int64_t observedDurationNs) const;

    // Chapter whose span contains the position: the latest start at or before
    // it, so a chapter owns its start instant and the boundary belongs to the
    // later chapter. -1 before the first start (and for an empty list).
    int currentIndex(int64_t positionNs) const;
    // First chapter starting after the position, -1 when there is none; never
    // wraps.
    int nextIndex(int64_t positionNs) const;
    // Last chapter starting before the position (so Prev right after landing on
    // a chapter start goes to the chapter before it), -1 before the first;
    // never wraps.
    int prevIndex(int64_t positionNs) const;
    // Start of `index`, or -1 when index is not a chapter. This is the
    // requested seek target, not a landing.
    int64_t jumpTarget(int index) const;
    // True when `index` is the chapter containing the position — the same
    // answer as currentIndex(), so at most one chapter is ever current. A seek
    // that lands on an earlier keyframe therefore keeps the chapter the
    // position is actually inside current until presentation reaches the new
    // start; the caller shows the requested target separately while seeking.
    bool isCurrent(int index, int64_t positionNs) const;

private:
    std::vector<ChapterEntry> entries_;
    int64_t durationNs_ = 0;
};

} // namespace player
