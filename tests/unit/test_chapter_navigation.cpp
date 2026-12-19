#include <doctest.h>

#include <cstdint>
#include <string>
#include <vector>

#include "player/chapter_navigation.hpp"

namespace {

using player::Chapter;
using player::ChapterNavigation;

constexpr int64_t kSecond = 1000000000LL;

Chapter chapter(int64_t startSeconds, int64_t endSeconds, std::string name = {}) {
    return Chapter{startSeconds * kSecond, endSeconds * kSecond, std::move(name)};
}

// {position, expected chapter} rows for the same three-chapter list.
struct IndexRow {
    int64_t positionNs;
    int expected;
};

} // namespace

TEST_CASE("chapterTimestampLabel renders H:MM:SS and never runs backwards") {
    const struct {
        int64_t positionNs;
        const char* expected;
    } rows[] = {
        {0, "0:00:00"},
        {5 * kSecond, "0:00:05"},
        {312 * kSecond, "0:05:12"},
        {312 * kSecond + 999999999, "0:05:12"}, // floored, not rounded up
        {3599 * kSecond, "0:59:59"},
        {3600 * kSecond, "1:00:00"},
        {10 * 3600 * kSecond, "10:00:00"},
        {-1, "0:00:00"},
    };
    for (const auto& row : rows)
        CHECK(player::chapterTimestampLabel(row.positionNs) == row.expected);
}

TEST_CASE("ChapterNavigation: no chapters means no chapter to navigate") {
    const ChapterNavigation nav({}, 1800 * kSecond);
    CHECK(nav.empty());
    CHECK(nav.count() == 0);
    CHECK(nav.currentIndex(0) == -1);
    CHECK(nav.nextIndex(0) == -1);
    CHECK(nav.prevIndex(0) == -1);
    CHECK(nav.jumpTarget(0) == -1);
    CHECK_FALSE(nav.isCurrent(0, 0));
}

TEST_CASE("ChapterNavigation: the current chapter contains the observed position") {
    const ChapterNavigation nav({chapter(0, 300, "Opening"), chapter(300, 900, "Middle"),
                                 chapter(900, 1800, "End")},
                                1800 * kSecond);
    REQUIRE(nav.count() == 3);
    CHECK(nav.entries()[0].label == "0:00:00 - Opening");
    CHECK(nav.entries()[1].label == "0:05:00 - Middle");

    const IndexRow rows[] = {
        {0, 0},
        {299 * kSecond, 0},
        {300 * kSecond, 1}, // a chapter owns its start instant
        {899 * kSecond, 1},
        {900 * kSecond, 2},
        {1800 * kSecond, 2},
        {9999 * kSecond, 2},
    };
    for (const auto& row : rows) CHECK(nav.currentIndex(row.positionNs) == row.expected);
}

TEST_CASE("ChapterNavigation: next and prev clamp at the edges and never wrap") {
    const ChapterNavigation nav({chapter(0, 300), chapter(300, 900), chapter(900, 1800)},
                                1800 * kSecond);
    const IndexRow next[] = {
        {0, 1},
        {299 * kSecond, 1},
        {300 * kSecond, 2},
        {899 * kSecond, 2},
        {900 * kSecond, -1}, // last chapter: nothing after it, no wrap
        {9999 * kSecond, -1},
    };
    for (const auto& row : next) CHECK(nav.nextIndex(row.positionNs) == row.expected);

    const IndexRow prev[] = {
        {0, -1}, // at the first start: nothing behind it, no wrap
        {1, 0},
        {299 * kSecond, 0},
        {300 * kSecond, 0}, // right after landing on chapter 1
        {450 * kSecond, 1}, // inside chapter 1: Prev restarts it
        {900 * kSecond, 1},
        {1800 * kSecond, 2},
    };
    for (const auto& row : prev) CHECK(nav.prevIndex(row.positionNs) == row.expected);
}

TEST_CASE("ChapterNavigation: a position before the first chapter start has no current") {
    const ChapterNavigation nav({chapter(600, 900, "Late")}, 1800 * kSecond);
    REQUIRE(nav.count() == 1);
    CHECK(nav.currentIndex(0) == -1);
    CHECK(nav.currentIndex(599 * kSecond) == -1);
    CHECK(nav.currentIndex(600 * kSecond) == 0);
    CHECK(nav.nextIndex(0) == 0);
    CHECK(nav.prevIndex(0) == -1);
    CHECK_FALSE(nav.isCurrent(0, 0));
}

TEST_CASE("ChapterNavigation: EOF and later chapter starts are omitted without reindexing") {
    const std::vector<Chapter> source{chapter(100, 200, "Late"), chapter(0, 30),
                                      chapter(59, 60, "Final picture"),
                                      chapter(60, 75, "At end"), chapter(0, 30, "Opening")};
    const ChapterNavigation known(source, 60 * kSecond);
    REQUIRE(known.count() == 2);
    CHECK(known.entries()[0].label == "0:00:00 - Opening");
    CHECK(known.entries()[1].label == "0:00:59 - Final picture");
    CHECK(known.jumpTarget(0) == 0);
    CHECK(known.jumpTarget(1) == 59 * kSecond);
    CHECK(known.jumpTarget(-1) == -1);
    CHECK(known.jumpTarget(2) == -1);
    CHECK(known.nextIndex(58 * kSecond) == 1);
    CHECK(known.nextIndex(59 * kSecond) == -1);
    CHECK(known.prevIndex(59 * kSecond) == 0);
    CHECK(known.currentIndex(60 * kSecond) == 1);

    // Nothing is fabricated when all starts lie outside the playable edit.
    const ChapterNavigation allRemoved({chapter(60, 100), chapter(100, 110)}, 60 * kSecond);
    CHECK(allRemoved.empty());

    // Unknown duration: keep actual starts, including what a later probe may
    // prove to be beyond the playable file. A bound only removes a suffix.
    const ChapterNavigation unknown(source, 0);
    REQUIRE(unknown.count() == 4);
    CHECK(unknown.jumpTarget(2) == 60 * kSecond);
    CHECK(unknown.jumpTarget(3) == 100 * kSecond);
    CHECK(unknown.countBefore(60 * kSecond) == 2);
    CHECK(unknown.boundedTo(60 * kSecond).entries() == known.entries());
    CHECK(unknown.boundedTo(-1).entries() == unknown.entries());
}

TEST_CASE("ChapterNavigation: duplicate and zero-length chapters collapse") {
    // loadChapters synthesizes a zero-length chapter at 0 for the pre-first
    // region: a lone zero-length chapter keeps its start.
    const ChapterNavigation synthesized({chapter(0, 0), chapter(100, 100, "A")}, 1800 * kSecond);
    REQUIRE(synthesized.count() == 2);
    CHECK(synthesized.entries()[0].label == "0:00:00");
    CHECK(synthesized.entries()[1].label == "0:01:40 - A");

    // Two chapters at one start are one chapter, and a real name wins over the
    // timestamp the first twin fell back to.
    const ChapterNavigation named({chapter(500, 600), chapter(500, 600, "Intro")},
                                  1800 * kSecond);
    REQUIRE(named.count() == 1);
    CHECK(named.entries()[0].label == "0:08:20 - Intro");

    const ChapterNavigation unnamed({chapter(500, 600), chapter(500, 600)}, 1800 * kSecond);
    REQUIRE(unnamed.count() == 1);
    CHECK(unnamed.entries()[0].label == "0:08:20");

    // Two names: the first one the container listed is the one shown.
    const ChapterNavigation bothNamed({chapter(0, 0, "A"), chapter(0, 0, "B")}, 1800 * kSecond);
    REQUIRE(bothNamed.count() == 1);
    CHECK(bothNamed.entries()[0].label == "0:00:00 - A");

    // A negative start clamps to 0 and then collapses onto a real 0 chapter.
    const ChapterNavigation negative({chapter(-5, 0, "X"), chapter(0, 0, "Y")}, 1800 * kSecond);
    REQUIRE(negative.count() == 1);
    CHECK(negative.entries()[0].startNs == 0);
    CHECK(negative.entries()[0].label == "0:00:00 - X");
}

TEST_CASE("ChapterNavigation: unknown and blank names fall back to the timestamp") {
    const ChapterNavigation nav({chapter(0, 10, ""), chapter(10, 20, "   "),
                                 chapter(20, 30, "Intro")},
                                1800 * kSecond);
    REQUIRE(nav.count() == 3);
    CHECK(nav.entries()[0].label == "0:00:00");
    CHECK(nav.entries()[1].label == "0:00:10");
    CHECK(nav.entries()[2].label == "0:00:20 - Intro");
}

TEST_CASE("ChapterNavigation: unsorted container order is sorted by start") {
    const ChapterNavigation nav({chapter(300, 400, "C"), chapter(0, 300, "A"),
                                 chapter(600, 900, "B")},
                                900 * kSecond);
    REQUIRE(nav.count() == 3);
    CHECK(nav.entries()[0].label == "0:00:00 - A");
    CHECK(nav.entries()[1].label == "0:05:00 - C");
    CHECK(nav.entries()[2].label == "0:10:00 - B");
}

TEST_CASE("ChapterNavigation: exactly one chapter is current at any position") {
    const ChapterNavigation nav({chapter(0, 300, "A"), chapter(300, 1800, "B")},
                                1800 * kSecond);
    const IndexRow rows[] = {
        {0, 0}, {1, 0}, {299 * kSecond, 0}, {300 * kSecond, 1}, {1799 * kSecond, 1},
        {1800 * kSecond, 1}, {9999 * kSecond, 1}, // a position past the last chapter
    };
    for (const auto& row : rows) {
        CAPTURE(row.positionNs);
        int marked = 0;
        for (int i = -1; i <= nav.count(); ++i) marked += nav.isCurrent(i, row.positionNs);
        CHECK(marked == 1);
        CHECK(nav.isCurrent(row.expected, row.positionNs));
        CHECK(nav.currentIndex(row.positionNs) == row.expected);
    }
    // Not a chapter: never current.
    CHECK_FALSE(nav.isCurrent(-1, 0));
    CHECK_FALSE(nav.isCurrent(2, 0));
}

TEST_CASE("ChapterNavigation: an early keyframe landing keeps the observed chapter current") {
    const ChapterNavigation nav({chapter(0, 300, "A"), chapter(300, 1800, "B")},
                                1800 * kSecond);
    // A jump to 5:00 that lands on a keyframe at 4:55 is still inside A: one
    // chapter is current, and it is the one presentation is actually in.
    CHECK(nav.isCurrent(0, 295 * kSecond));
    CHECK_FALSE(nav.isCurrent(1, 295 * kSecond));
    // Presentation crossing the start moves the single marker to B.
    CHECK_FALSE(nav.isCurrent(0, 300 * kSecond));
    CHECK(nav.isCurrent(1, 300 * kSecond));
}

TEST_CASE("ChapterNavigation: a four-hour chapter list marks one long chapter") {
    const int64_t h4 = 4 * 3600 * kSecond;
    const ChapterNavigation nav({chapter(0, 3600, "One"), chapter(3600, 7200, "Two"),
                                 chapter(7200, 14400, "Three")},
                                h4);
    REQUIRE(nav.count() == 3);
    CHECK(nav.jumpTarget(2) == 2 * 3600 * kSecond);
    // Deep inside the four-hour file, exactly one chapter is current and the
    // arithmetic has not wrapped.
    CHECK(nav.currentIndex(h4 - 1) == 2);
    CHECK(nav.isCurrent(2, h4 - 1));
    CHECK(nav.isCurrent(2, 3 * 3600 * kSecond));
    CHECK_FALSE(nav.isCurrent(1, 3 * 3600 * kSecond));
    CHECK(nav.nextIndex(h4 - 1) == -1);
    CHECK(nav.prevIndex(h4 - 1) == 2);
}

TEST_CASE("ChapterNavigation: a zero duration chapter still marks exactly one chapter") {
    // A container chapter with start == end (no length) is an ordinary chapter
    // for navigation: its start places it, the next start ends it, and it never
    // adds a second current marker.
    const ChapterNavigation nav({chapter(0, 0, "Lead"), chapter(500, 500, "Cue"),
                                 chapter(900, 900, "Main")},
                                1800 * kSecond);
    REQUIRE(nav.count() == 3);
    CHECK(nav.entries()[1].label == "0:08:20 - Cue");
    CHECK(nav.currentIndex(499 * kSecond) == 0);
    CHECK(nav.currentIndex(500 * kSecond) == 1);
    CHECK(nav.currentIndex(899 * kSecond) == 1);
    CHECK(nav.currentIndex(900 * kSecond) == 2);
    CHECK(nav.isCurrent(1, 500 * kSecond));
    CHECK_FALSE(nav.isCurrent(0, 500 * kSecond));
    CHECK_FALSE(nav.isCurrent(2, 500 * kSecond));
    CHECK(nav.prevIndex(500 * kSecond) == 0);
}

TEST_CASE("ChapterNavigation: duplicate timestamps keep one current chapter") {
    const ChapterNavigation nav({chapter(0, 600, "A"), chapter(600, 900, "B"),
                                 chapter(600, 900, "B again")},
                                900 * kSecond);
    REQUIRE(nav.count() == 2);
    CHECK(nav.entries()[1].label == "0:10:00 - B");
    CHECK(nav.currentIndex(600 * kSecond) == 1);
    CHECK(nav.isCurrent(1, 600 * kSecond));
    CHECK_FALSE(nav.isCurrent(0, 600 * kSecond));
    CHECK(nav.nextIndex(600 * kSecond) == -1);
}

TEST_CASE("ChapterNavigation: an elapsed position and elapsed chapters share one timeline") {
    const int64_t S = 1000000000LL;
    // The same chapter list read two ways: from the container's absolute
    // timeline (starts at 300 s and 360 s, as an MPEG-TS service carries them)
    // and elapsed from the attempt's origin, which is what the demuxer publishes
    // and what a position is in (Astra H9: the container origin used to reach the
    // chapter list but not the position, putting every chapter 300 s away).
    const ChapterNavigation absolute({chapter(300, 360, "Opening"), chapter(360, 900, "Middle")},
                                     600 * S);
    const ChapterNavigation elapsed({chapter(0, 60, "Opening"), chapter(60, 600, "Middle")},
                                    600 * S);
    // A position observed 61 s into the movie:
    CHECK(absolute.currentIndex(61 * S) == -1); // no chapter contains it there
    CHECK(elapsed.currentIndex(61 * S) == 1);   // the second chapter, where it is
    // The chapter jump target is in the same units as the position it is
    // compared with, so the ordinary seek path receives the elapsed instant.
    CHECK(absolute.jumpTarget(1) == 360 * S);
    CHECK(elapsed.jumpTarget(1) == 60 * S);
    // The label the viewer reads is the elapsed timestamp too, so the chapter
    // list and the position readout agree.
    CHECK(elapsed.entries()[1].label.rfind("0:01:00", 0) == 0);
    CHECK(absolute.entries()[1].label.rfind("0:06:00", 0) == 0);
}
