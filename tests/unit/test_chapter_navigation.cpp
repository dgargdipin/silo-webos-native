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

TEST_CASE("ChapterNavigation: a chapter beyond the duration is clamped, not invented") {
    const ChapterNavigation known({chapter(0, 30), chapter(100, 200, "Late")}, 60 * kSecond);
    REQUIRE(known.count() == 2);
    CHECK(known.entries()[1].startNs == 60 * kSecond);
    CHECK(known.jumpTarget(0) == 0);
    CHECK(known.jumpTarget(1) == 60 * kSecond);
    CHECK(known.jumpTarget(-1) == -1);
    CHECK(known.jumpTarget(2) == -1);

    // Several chapters past the end collapse onto the clamped start.
    const ChapterNavigation pastEnd({chapter(0, 10), chapter(100, 110), chapter(200, 210)},
                                    60 * kSecond);
    CHECK(pastEnd.count() == 2);

    // Unknown duration: the container start is the target, unclamped.
    const ChapterNavigation unknown({chapter(0, 30), chapter(100, 200)}, 0);
    CHECK(unknown.jumpTarget(1) == 100 * kSecond);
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

TEST_CASE("ChapterNavigation: isCurrent tolerates a landing on an earlier keyframe") {
    const ChapterNavigation nav({chapter(0, 300, "A"), chapter(300, 1800, "B")},
                                1800 * kSecond);
    const int64_t start = 300 * kSecond;
    const int64_t tolerance = ChapterNavigation::kLandingToleranceNs;

    // Landed on the chapter start itself.
    CHECK(nav.currentIndex(start) == 1);
    CHECK(nav.isCurrent(1, start));
    CHECK_FALSE(nav.isCurrent(0, start));

    // Landed on a keyframe before the start: the observed chapter stands, and
    // the chapter the viewer picked is still marked as landing there.
    CHECK(nav.currentIndex(start - 5 * kSecond) == 0);
    CHECK(nav.isCurrent(0, start - 5 * kSecond));
    CHECK(nav.isCurrent(1, start - 5 * kSecond));

    // The tolerance is the documented boundary, not a guess.
    CHECK(nav.isCurrent(1, start - tolerance));
    CHECK_FALSE(nav.isCurrent(1, start - tolerance - 1));
    CHECK(nav.isCurrent(0, start - tolerance - 1)); // the observed chapter still is one

    // Never mark a chapter more than one ahead, nor an index that is not one.
    CHECK_FALSE(nav.isCurrent(2, start));
    CHECK_FALSE(nav.isCurrent(-1, start));
}
