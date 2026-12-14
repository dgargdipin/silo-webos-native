#include <doctest.h>

#include "ether/contract.hpp"
#include "media/library_store.hpp"

/// A viewer finishes a recording with no declared duration, replays the
/// same file the next day and presses Back twelve minutes into the replay.
TEST_CASE("QA an unfinished replay with unknown duration returns to Continue Watching") {
    media::LibraryStore library;
    const std::string uri = "/recordings/concert.mkv";
    const std::string id = "concert-original";
    library.recordCompletion(id, "Concert", uri, 0, 1000);
    REQUIRE_FALSE(library.checkpoint(id).has_value());

    constexpr int64_t position = 720'000'000'000;
    library.recordProgress(id, "Concert", uri, media::IdentityStrength::Verified, position, 0,
                           86'401'000);
    const auto* entry = library.find(id);
    REQUIRE(entry);
    REQUIRE(entry->positionNs == position);
    CAPTURE(entry->positionNs);
    CAPTURE(entry->durationNs);
    CAPTURE(entry->watched);
    CHECK(library.recent(1).size() == 1);
    const auto checkpoint = library.checkpoint(id);
    REQUIRE(checkpoint.has_value());
    CHECK(checkpoint->positionNs == position);
}

/// The viewer pauses an Ether original and exits. Section 7 allows the stop
/// response to include the final sample that Ether actually recorded.
TEST_CASE("QA Ether preserves the accepted resume sample on a stopped reply") {
    const auto reply = ether::parseProgressAck(R"({
        "outcome":"stopped", "stop_id":"qa-stop",
        "accepted":{"position":1832.25,"sequence":17,"is_paused":true}
    })");
    REQUIRE(reply.ok());
    REQUIRE(reply.value.stopId == "qa-stop");
    CAPTURE(reply.value.outcome);
    CHECK(reply.value.positionSeconds == 1832.25);
    CHECK(reply.value.sequence == 17);
    CHECK(reply.value.isPaused);
}
