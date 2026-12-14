#include <doctest.h>

#include <cstdint>
#include <random>
#include <string>
#include <vector>

#include "../support/packet_ledger.hpp"
#include "../support/scripted_pipeline.hpp"
#include "../support/virtual_clock.hpp"

// Independent playback test infrastructure: the doubles raise only what a test
// scripts, so "accepted but no frame" and "EOS never settled" are observable
// facts instead of assumptions about the production adapter.
namespace {

using player::CallbackEvent;
using testsupport::PacketLedger;
using testsupport::ScriptedPipeline;
using testsupport::ScriptedPipelineBehavior;
using testsupport::VirtualClock;

player::LoadSpec loadSpec() {
    player::LoadSpec spec;
    spec.videoCodec = "HEVC";
    spec.audioCodec = "EAC3";
    spec.width = 3840;
    spec.height = 2160;
    spec.fpsRate = 24;
    spec.fpsScale = 1;
    return spec;
}

player::Packet makePacket(player::StreamKind kind, int streamIndex, uint64_t sequence,
                          int64_t ptsNs, const std::string& bytes) {
    player::Packet packet;
    packet.kind = kind;
    packet.streamIndex = streamIndex;
    packet.seq = sequence;
    packet.ptsNs = ptsNs;
    packet.hasPts = true;
    packet.dtsNs = ptsNs;
    packet.hasDts = true;
    packet.durationNs = 40000000;
    packet.keyFrame = kind == player::StreamKind::Video;
    packet.data = std::make_shared<const std::string>(bytes);
    return packet;
}

// The normal firmware path: a synchronous LOADCOMPLETED inside Load(), which
// owns the initial Play. Everything after it is scripted.
ScriptedPipelineBehavior playingBehavior() {
    ScriptedPipelineBehavior behavior;
    behavior.inlineLoadCompleted = 1;
    return behavior;
}

} // namespace

TEST_CASE("t1 scripted adapter accepts feed without frames") {
    VirtualClock clock;
    ScriptedPipeline pipeline(clock, playingBehavior());
    std::string error;
    REQUIRE(pipeline.load(loadSpec(), error));

    // Readiness is the evidence the load's own completion produced, not an
    // assumption about the double.
    player::PipelineStats stats = pipeline.stats();
    CHECK(stats.generation == 1);
    CHECK(stats.loaded);
    CHECK(stats.playAccepted);
    CHECK(pipeline.plays() == 1);

    CHECK(pipeline.feed(makePacket(player::StreamKind::Video, 0, 1, 100000000, "video-1")) ==
          player::FeedResult::Ok);
    CHECK(pipeline.feed(makePacket(player::StreamKind::Audio, 1, 2, 100000000, "audio-1")) ==
          player::FeedResult::Ok);

    // Acceptance is not progress: no frame exists until one is scripted.
    stats = pipeline.stats();
    CHECK(stats.frameReady == 0);
    CHECK_FALSE(stats.hasPresentationPts);
    CHECK(stats.fedVideoPackets == 1);
    CHECK(stats.fedAudioPackets == 1);

    const PacketLedger::Counts counts = pipeline.ledger().counts();
    CHECK(counts.submissions == 2);
    CHECK(counts.accepted == 2);
    CHECK(counts.refused == 0);
    CHECK(counts.packets == 2);
    CHECK(counts.terminal());
    CHECK(pipeline.ledger().identityPreserved());

    // The frame appears only when the firmware callback is delivered.
    pipeline.schedule({.dueNs = clock.nowNs() + 20000000,
                       .event = CallbackEvent::FrameReady,
                       .numValue = 100000000});
    CHECK(pipeline.deliverDue() == 0); // not due yet: nothing is inferred early
    clock.advance(20000000);
    CHECK(pipeline.deliverDue() == 1);
    stats = pipeline.stats();
    CHECK(stats.frameReady == 1);
    CHECK(stats.hasPresentationPts);
    CHECK(stats.presentationPtsNs == 100000000);
}

TEST_CASE("t1 scripted adapter playing callback before play return") {
    VirtualClock clock;
    ScriptedPipelineBehavior behavior;
    behavior.playingBeforePlayReturns = true; // no inline LOADCOMPLETED: the test drives Play
    ScriptedPipeline pipeline(clock, behavior);
    std::string error;
    REQUIRE(pipeline.load(loadSpec(), error));
    CHECK(pipeline.plays() == 0); // nothing plays until a completion arrives

    REQUIRE(pipeline.play());
    player::PipelineStats stats = pipeline.stats();
    // PLAYING arrived from inside Play(), before Play() was accepted: the
    // observation is latched, and acceptance still comes from the ABI result.
    CHECK(pipeline.inlinePlayingBeforeAcceptance());
    CHECK(stats.playingObserved);
    CHECK(stats.playAccepted);
    CHECK(stats.playing);

    // A rejected Play latches the observation but never the acceptance, and it
    // is terminal for this Load (no silent fallback to feeding anyway).
    ScriptedPipelineBehavior rejected = behavior;
    rejected.playOk = false;
    ScriptedPipeline refused(clock, rejected);
    REQUIRE(refused.load(loadSpec(), error));
    CHECK_FALSE(refused.play());
    stats = refused.stats();
    CHECK(refused.inlinePlayingBeforeAcceptance());
    CHECK(stats.playingObserved);
    CHECK_FALSE(stats.playAccepted);
    CHECK_FALSE(stats.playing);
    CHECK(stats.startupFailed);

    const player::Packet head = makePacket(player::StreamKind::Video, 0, 1, 0, "video-1");
    CHECK(refused.feed(head) == player::FeedResult::Error);
    const PacketLedger::Counts counts = refused.ledger().counts();
    CHECK(counts.submissions == 1);
    CHECK(counts.failed == 1);
    CHECK(counts.accepted == 0);
    CHECK(counts.terminal());
    CHECK(refused.stats().feedErrors == 1);
}

TEST_CASE("t1 scripted adapter refuses then accepts the identical head") {
    VirtualClock clock;
    ScriptedPipelineBehavior behavior = playingBehavior();
    behavior.refuseVideoFeeds = 1; // the first video feed is backpressured
    ScriptedPipeline pipeline(clock, behavior);
    std::string error;
    REQUIRE(pipeline.load(loadSpec(), error));

    const player::Packet head = makePacket(player::StreamKind::Video, 0, 42, 0, "frame-bytes");
    CHECK(pipeline.feed(head) == player::FeedResult::BufferFull);
    CHECK(pipeline.feed(head) == player::FeedResult::Ok); // same retained head
    PacketLedger::Counts counts = pipeline.ledger().counts();
    CHECK(counts.submissions == 2);
    CHECK(counts.accepted == 1);
    CHECK(counts.refused == 1);
    CHECK(counts.retried == 1);
    CHECK(counts.packets == 1);
    CHECK(counts.terminal());
    CHECK(pipeline.ledger().identityPreserved());

    // The hazard this catches: different bytes behind the same identity.
    player::Packet corrupted = head;
    corrupted.data = std::make_shared<const std::string>("frame-bytes-corrupt");
    CHECK(pipeline.feed(corrupted) == player::FeedResult::Ok);
    CHECK_FALSE(pipeline.ledger().identityPreserved());
    CHECK(pipeline.ledger().retryAfterTerminal());
    counts = pipeline.ledger().counts();
    CHECK(counts.packets == 1);
    CHECK(counts.accepted == 2);
    CHECK_FALSE(counts.terminal()); // two acceptances for one packet
}

TEST_CASE("t1 packet ledger accounts every packet exactly once") {
    PacketLedger ledger;
    const player::Packet video = makePacket(player::StreamKind::Video, 0, 7, 1000000, "payload-A");
    ledger.recordSubmit(video, testsupport::FeedOutcome::Refused, 5000000);
    ledger.recordSubmit(video, testsupport::FeedOutcome::Accepted, 9000000);
    ledger.recordDiscard(makePacket(player::StreamKind::Subtitle, 3, 9, 0, "subtitle"), 12000000);

    const PacketLedger::Counts counts = ledger.counts();
    CHECK(counts.packets == 2);
    CHECK(counts.submissions == 2);
    CHECK(counts.accepted == 1);
    CHECK(counts.refused == 1);
    CHECK(counts.discarded == 1);
    CHECK(counts.retried == 1);
    CHECK(counts.terminal()); // accepted + failed + discarded accounts for both

    const std::vector<testsupport::PacketEntry> attempts = ledger.attempts(7);
    REQUIRE(attempts.size() == 2);
    CHECK(attempts[0].outcome == testsupport::FeedOutcome::Refused);
    CHECK(attempts[1].outcome == testsupport::FeedOutcome::Accepted);
    CHECK(attempts[0].attempt < attempts[1].attempt);
    CHECK(attempts[0].payloadHash == attempts[1].payloadHash);
    CHECK(attempts[0].payloadHash == PacketLedger::hashBytes("payload-A"));
    CHECK(ledger.identityPreserved());
}

TEST_CASE("t1 scripted adapter rejects duplicate and stale eos by identity") {
    VirtualClock clock;
    ScriptedPipeline pipeline(clock, playingBehavior());
    std::string error;
    REQUIRE(pipeline.load(loadSpec(), error));
    const uint64_t loadContext = pipeline.callbackContext();
    CHECK(loadContext == 1);

    // pushEos() reserves a request; nothing settles until the callback arrives.
    REQUIRE(pipeline.pushEos());
    player::PipelineStats stats = pipeline.stats();
    CHECK(stats.eosRequested == 1);
    CHECK(stats.eosPending == 1);
    CHECK(stats.eosPendingGeneration == 1);
    CHECK_FALSE(stats.eosSettled);
    CHECK(pipeline.feed(makePacket(player::StreamKind::Video, 0, 1, 0, "video-1")) ==
          player::FeedResult::Ok);
    CHECK(pipeline.stats().eosPending == 1); // a feed is not an EOS completion

    pipeline.schedule({.dueNs = clock.nowNs(), .event = CallbackEvent::EndOfStream});
    CHECK(pipeline.deliverDue() == 1);
    stats = pipeline.stats();
    CHECK(stats.eosCompleted == 1);
    CHECK(stats.eosPending == 0);
    CHECK(stats.eosSettled);
    CHECK(stats.eosSettledRequest == 1);
    CHECK(stats.eosSettledGeneration == 1);
    CHECK(stats.eosStaleRejected == 0);

    // The request is consumed: a duplicate completion cannot settle it again.
    pipeline.schedule({.dueNs = clock.nowNs(), .event = CallbackEvent::EndOfStream});
    CHECK(pipeline.deliverDue() == 1);
    stats = pipeline.stats();
    CHECK(stats.eosStaleRejected == 1);
    CHECK(stats.eosCompleted == 1);
    CHECK(stats.eosSettledRequest == 1);

    // A completion queued for the retired Load arrives after teardown + reload.
    pipeline.schedule({.dueNs = clock.nowNs() + 10000000, .event = CallbackEvent::EndOfStream});
    CHECK(pipeline.unload(300, error));
    REQUIRE(pipeline.load(loadSpec(), error));
    CHECK(pipeline.callbackContext() == 2);
    clock.advance(10000000);
    CHECK(pipeline.deliverDue() == 1);
    stats = pipeline.stats();
    CHECK(stats.staleCallbacks == 1); // rejected by registration identity
    CHECK(stats.eosStaleRejected == 1); // unchanged: EosTracker never saw it
    CHECK(stats.generation == 2);

    // The new Load owns its own request identity.
    REQUIRE(pipeline.pushEos());
    CHECK(pipeline.stats().eosRequested == 2);
    pipeline.schedule({.dueNs = clock.nowNs(), .event = CallbackEvent::EndOfStream});
    CHECK(pipeline.deliverDue() == 1);
    stats = pipeline.stats();
    CHECK(stats.eosCompleted == 2);
    CHECK(stats.eosPending == 0);
    CHECK(stats.eosSettledRequest == 2);
    CHECK(stats.eosSettledGeneration == 2);
    CHECK(stats.eosStaleRejected == 1);
}

TEST_CASE("t1 scripted adapter rejects a callback from a retired load registration") {
    VirtualClock clock;
    ScriptedPipeline pipeline(clock, playingBehavior());
    std::string error;
    REQUIRE(pipeline.load(loadSpec(), error));

    // Callbacks the firmware queued for Load 1 while it was current.
    pipeline.schedule({.dueNs = clock.nowNs() + 10000000,
                       .event = CallbackEvent::FrameReady,
                       .numValue = 500000000});
    pipeline.schedule({.dueNs = clock.nowNs() + 10000000, .event = CallbackEvent::EndOfStream});

    CHECK(pipeline.unload(300, error));
    REQUIRE(pipeline.load(loadSpec(), error));
    CHECK(pipeline.callbackContext() == 2);

    clock.advance(10000000);
    CHECK(pipeline.deliverDue() == 2); // both raised, both rejected by identity
    const player::PipelineStats stats = pipeline.stats();
    CHECK(stats.staleCallbacks == 2);
    CHECK(stats.frameReady == 0);
    CHECK_FALSE(stats.hasPresentationPts);
    CHECK(stats.endOfStream == 0); // rejected before the event is processed
    CHECK(stats.eosStaleRejected == 0);

    // The same callback from the current registration is accepted.
    pipeline.schedule({.dueNs = clock.nowNs(), .event = CallbackEvent::FrameReady, .numValue = 40000000});
    CHECK(pipeline.deliverDue() == 1);
    CHECK(pipeline.stats().frameReady == 1);
    CHECK(pipeline.stats().presentationPtsNs == 40000000);
}

TEST_CASE("t1 scripted adapter delivers reordered callbacks by deadline") {
    VirtualClock clock;
    ScriptedPipelineBehavior behavior; // nothing inline: the script owns the order
    ScriptedPipeline pipeline(clock, behavior);
    std::string error;
    REQUIRE(pipeline.load(loadSpec(), error));

    const int64_t start = clock.nowNs();
    // The firmware is not obliged to deliver in ABI order.
    pipeline.schedule({.dueNs = start + 1000000, .event = CallbackEvent::FrameReady, .numValue = 500000000});
    pipeline.schedule({.dueNs = start + 2000000, .event = CallbackEvent::LoadCompleted});
    pipeline.schedule({.dueNs = start + 3000000, .event = CallbackEvent::EndOfStream});
    // Equal deadlines keep scheduling order.
    pipeline.schedule({.dueNs = start + 4000000, .event = CallbackEvent::FrameReady, .numValue = 100});
    pipeline.schedule({.dueNs = start + 4000000, .event = CallbackEvent::FrameReady, .numValue = 200});

    clock.advance(10000000);
    CHECK(pipeline.deliverDue() == 5);
    const player::PipelineStats stats = pipeline.stats();
    REQUIRE(stats.recentEventRecords.size() == 5);
    CHECK(stats.recentEventRecords[0].type == "FRAMEREADY");
    CHECK(stats.recentEventRecords[0].numValue == 500000000);
    CHECK(stats.recentEventRecords[1].type == "LOADCOMPLETED");
    CHECK(stats.recentEventRecords[2].type == "ENDOFSTREAM");
    CHECK(stats.recentEventRecords[3].numValue == 100);
    CHECK(stats.recentEventRecords[4].numValue == 200);

    CHECK(stats.frameReady == 3); // the early frame is progress, not discarded
    CHECK(stats.hasPresentationPts);
    CHECK(stats.playAccepted); // the completion still owns the initial Play
    CHECK(pipeline.plays() == 1);
    // An EOS with no reserved request is rejected by identity: a callback never
    // invents a request.
    CHECK(stats.endOfStream == 1);
    CHECK_FALSE(stats.eosSettled);
    CHECK(stats.eosCompleted == 0);
    CHECK(stats.eosStaleRejected == 1);
}

TEST_CASE("t1 scripted adapter counts a duplicate LOADCOMPLETED in one generation") {
    VirtualClock clock;
    ScriptedPipeline pipeline(clock, playingBehavior());
    std::string error;
    REQUIRE(pipeline.load(loadSpec(), error));
    REQUIRE(pipeline.plays() == 1);

    // The firmware raises a second LOADCOMPLETED for the SAME Load: the
    // generation already reserved and dispatched its single initial Play, so the
    // duplicate is counted and plays nothing.
    pipeline.schedule({.dueNs = clock.nowNs(), .event = CallbackEvent::LoadCompleted});
    CHECK(pipeline.deliverDue() == 1);
    const player::PipelineStats stats = pipeline.stats();
    CHECK(stats.playDuplicates == 1);
    CHECK(stats.playRequests == 1);
    CHECK(pipeline.plays() == 1);
}

TEST_CASE("t1 scripted adapter gives a reload its own initial Play") {
    VirtualClock clock;
    ScriptedPipeline pipeline(clock, playingBehavior());
    std::string error;
    REQUIRE(pipeline.load(loadSpec(), error));
    REQUIRE(pipeline.plays() == 1);
    REQUIRE(pipeline.unload(100, error));

    // A second Load is a new generation with its own reservation: its completion
    // is not a duplicate of the retired Load's, so it plays once.
    REQUIRE(pipeline.load(loadSpec(), error));
    const player::PipelineStats stats = pipeline.stats();
    CHECK(stats.generation == 2);
    CHECK(stats.loaded);
    CHECK(stats.playAccepted);
    CHECK(stats.playDuplicates == 0);
    CHECK(stats.playRequests == 1);
    CHECK(pipeline.plays() == 2);
}

TEST_CASE("t1 scripted adapter never settles an eos the firmware omitted") {
    VirtualClock clock;
    ScriptedPipeline pipeline(clock, playingBehavior());
    std::string error;
    REQUIRE(pipeline.load(loadSpec(), error));
    REQUIRE(pipeline.pushEos());

    // copies = 0: the completion the firmware never delivered.
    pipeline.schedule({.dueNs = clock.nowNs() + 1000000,
                       .copies = 0,
                       .event = CallbackEvent::EndOfStream});
    clock.advance(5000000);
    CHECK(pipeline.deliverDue() == 0);
    CHECK(pipeline.droppedCallbacks() == 1);

    // Silence is not success: the request is still owed and nothing settled it.
    const player::PipelineStats stats = pipeline.stats();
    CHECK(stats.eosRequested == 1);
    CHECK(stats.eosPending == 1);
    CHECK_FALSE(stats.eosSettled);
    CHECK(stats.eosCompleted == 0);
    CHECK(stats.eosAbiCalls == 1);
}

namespace {

player::Packet framePacket(int index) {
    return makePacket(player::StreamKind::Video, 0, static_cast<uint64_t>(index + 1),
                      index * 40000000, "video-" + std::to_string(index));
}

std::string traceOf(const ScriptedPipeline& pipeline) {
    std::string trace;
    for (const testsupport::PacketEntry& entry : pipeline.ledger().entries()) {
        trace += std::to_string(entry.attempt) + ":" + std::to_string(entry.sequence) + ":" +
                 std::to_string(static_cast<int>(entry.kind)) + ":" +
                 std::to_string(entry.payloadHash) + ":" +
                 std::to_string(static_cast<int>(entry.outcome)) + ":" +
                 std::to_string(entry.atNs) + ";";
    }
    const player::PipelineStats stats = pipeline.stats();
    trace += "frames=" + std::to_string(stats.frameReady) +
             ",eos=" + std::to_string(stats.eosCompleted) +
             ",stale=" + std::to_string(stats.eosStaleRejected) +
             ",callbacks=" + std::to_string(stats.eosCallbacks) +
             ",feedOk=" + std::to_string(stats.feedOk) +
             ",bufferFull=" + std::to_string(stats.feedBufferFull) +
             ",endOfStream=" + std::to_string(stats.endOfStream);
    for (const player::PipelineEvent& event : stats.recentEventRecords)
        trace += "|" + event.type + "/" + std::to_string(event.numValue);
    return trace;
}

struct ScenarioResult {
    std::string trace;
    bool identityPreserved = false;
    bool retryAfterTerminal = false;
    bool terminal = false;
};

// One adversarial run driven by the seed alone: backpressure, dropped and
// duplicated frame callbacks, then a delayed EOS completion.
ScenarioResult runScenario(uint32_t seed) {
    std::mt19937 rng(seed);
    VirtualClock clock;
    ScriptedPipelineBehavior behavior;
    behavior.inlineLoadCompleted = 1;
    behavior.refuseVideoFeeds = static_cast<int>(rng() % 3);
    ScriptedPipeline pipeline(clock, behavior);
    std::string error;
    if (!pipeline.load(loadSpec(), error)) return ScenarioResult{};

    for (int index = 0; index < 4; ++index) {
        const player::Packet video = framePacket(index);
        // A refused head is retried byte-for-byte while the clock runs out the
        // backpressure window.
        while (pipeline.feed(video) == player::FeedResult::BufferFull) clock.advance(4000000);
    }
    for (int index = 0; index < 3; ++index) {
        pipeline.schedule({.dueNs = clock.nowNs() + static_cast<int64_t>(rng() % 5) * 1000000,
                           .copies = static_cast<int>(rng() % 3), // 0 missing, 2 duplicated
                           .event = CallbackEvent::FrameReady,
                           .numValue = index * 40000000});
    }
    clock.advance(10000000);
    pipeline.deliverDue();
    if (pipeline.pushEos()) {
        pipeline.schedule({.dueNs = clock.nowNs() + static_cast<int64_t>(rng() % 4) * 1000000,
                           .event = CallbackEvent::EndOfStream});
        clock.advance(10000000);
        pipeline.deliverDue();
    }
    ScenarioResult result;
    result.trace = traceOf(pipeline);
    result.identityPreserved = pipeline.ledger().identityPreserved();
    result.retryAfterTerminal = pipeline.ledger().retryAfterTerminal();
    result.terminal = pipeline.ledger().counts().terminal();
    return result;
}

} // namespace

TEST_CASE("t1 scripted replay is deterministic from a seed") {
    const ScenarioResult first = runScenario(20261213u);
    const ScenarioResult again = runScenario(20261213u);
    // Same seed, identical packets, callback order and evidence.
    CHECK(again.trace == first.trace);
    CHECK(first.identityPreserved);
    CHECK_FALSE(first.retryAfterTerminal);
    CHECK(first.terminal);
    // The seed really drives the script, otherwise replay proves nothing.
    CHECK(runScenario(4242u).trace != first.trace);
}
