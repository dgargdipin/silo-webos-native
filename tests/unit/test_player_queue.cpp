#include <doctest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <climits>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "player/packet_queue.hpp"
#include "player/pipeline_adapter.hpp"

namespace {

player::Packet makePacket(player::StreamKind kind, int64_t ptsNs, const std::string& bytes, uint64_t seq) {
    player::Packet p;
    p.kind = kind;
    p.streamIndex = kind == player::StreamKind::Video ? 0 : 1;
    p.hasPts = true;
    p.ptsNs = ptsNs;
    p.dtsNs = ptsNs;
    p.data = std::make_shared<const std::string>(bytes);
    p.seq = seq;
    return p;
}

// Media-timeline packet producer (one stream).
struct MediaStream {
    player::StreamKind kind;
    int64_t intervalNs;
    int64_t nextPtsNs = 0;
    uint64_t seq = 1;
};

player::FeedOutcome acceptFeed(player::FeedChoice, const player::Packet&) {
    player::FeedOutcome out;
    out.elapsedNs = 1000;
    out.attempt = player::FeedAttempt::Accepted;
    return out;
}

player::Packet timedPacket(player::StreamKind kind, int64_t ptsNs, int64_t durationNs, uint64_t seq) {
    player::Packet p = makePacket(kind, ptsNs, "x", seq);
    p.durationNs = durationNs;
    return p;
}

player::Packet nextPacket(MediaStream& s) {
    player::Packet p;
    p.kind = s.kind;
    p.streamIndex = s.kind == player::StreamKind::Video ? 0 : 1;
    p.hasPts = true;
    p.ptsNs = s.nextPtsNs;
    p.dtsNs = s.nextPtsNs;
    p.durationNs = s.intervalNs;
    p.data = std::make_shared<const std::string>("x");
    p.seq = s.seq++;
    s.nextPtsNs += s.intervalNs;
    return p;
}

// Fake Starfish feed: accepts by default, can refuse a stream N times.
struct FakePipe {
    // Variable Feed cost (10 us .. 220 us), not a fixed 50 us assumption:
    // the pump must honour its elapsed-work bound with real call variance.
    std::vector<int64_t> costsNs{10000, 50000, 220000, 12000, 150000};
    size_t costIndex = 0;
    int videoRefusalsLeft = 0;
    int audioRefusalsLeft = 0;
    std::vector<uint64_t> videoFed;
    std::vector<uint64_t> audioFed;

    int64_t nextCostNs() { return costsNs[costIndex++ % costsNs.size()]; }

    player::FeedOutcome operator()(player::FeedChoice choice, const player::Packet& p) {
        player::FeedOutcome out;
        out.elapsedNs = nextCostNs();
        int& refusals =
            choice == player::FeedChoice::Video ? videoRefusalsLeft : audioRefusalsLeft;
        if (refusals > 0) {
            --refusals;
            out.attempt = player::FeedAttempt::Refused;
            return out;
        }
        out.attempt = player::FeedAttempt::Accepted;
        (choice == player::FeedChoice::Video ? videoFed : audioFed).push_back(p.seq);
        return out;
    }
};

struct TraceResult {
    uint64_t acceptedVideo = 0;
    uint64_t acceptedAudio = 0;
    int64_t minVideoLeadNs = INT64_MAX;
    int64_t minAudioLeadNs = INT64_MAX;
    size_t maxVideoQueue = 0;
    size_t maxAudioQueue = 0;
};

// Replays a UI-driven trace: demux reads ahead independently of
// presentation, the scheduler pumps at each irregular UI tick. Lead is
// sampled both before and after the pump so starvation between wakes is not
// hidden by the work the pump just did.
TraceResult runTrace(int64_t uiIntervalNs, int64_t durationNs, int64_t audioIntervalNs,
                     int64_t videoIntervalNs) {
    player::PacketQueue videoQ, audioQ;
    player::FeedScheduler sched;
    FakePipe pipe;
    MediaStream video{player::StreamKind::Video, videoIntervalNs};
    MediaStream audio{player::StreamKind::Audio, audioIntervalNs};
    TraceResult result;
    const int64_t lookAheadNs = 1600LL * 1000 * 1000;
    for (int64_t nowNs = 0; nowNs < durationNs; nowNs += uiIntervalNs) {
        while (video.nextPtsNs <= nowNs + lookAheadNs &&
               videoQ.push(nextPacket(video)) == player::PushResult::Ok) {
        }
        while (audio.nextPtsNs <= nowNs + lookAheadNs &&
               audioQ.push(nextPacket(audio)) == player::PushResult::Ok) {
        }
        sched.onPresentation(nowNs);
        auto sampleLead = [&] {
            if (nowNs <= 500LL * 1000 * 1000) return; // after startup
            if (sched.hasAccepted(player::StreamKind::Video))
                result.minVideoLeadNs = std::min(result.minVideoLeadNs,
                                                sched.acceptedEndNs(player::StreamKind::Video) - nowNs);
            if (sched.hasAccepted(player::StreamKind::Audio))
                result.minAudioLeadNs = std::min(result.minAudioLeadNs,
                                                sched.acceptedEndNs(player::StreamKind::Audio) - nowNs);
        };
        sampleLead(); // what the previous wake left for this tick
        sched.pump(nowNs, videoQ, audioQ, pipe);
        sampleLead(); // after this wake
        result.maxVideoQueue = std::max(result.maxVideoQueue, videoQ.size());
        result.maxAudioQueue = std::max(result.maxAudioQueue, audioQ.size());
    }
    result.acceptedVideo = videoQ.accepted();
    result.acceptedAudio = audioQ.accepted();
    return result;
}

} // namespace

TEST_CASE("packet queue: FIFO accept + pop accounting") {
    player::PacketQueue q;
    REQUIRE(q.push(makePacket(player::StreamKind::Video, 0, "aaaa", 1)) == player::PushResult::Ok);
    REQUIRE(q.push(makePacket(player::StreamKind::Audio, 100, "bb", 2)) == player::PushResult::Ok);
    CHECK(q.size() == 2);
    CHECK(q.bytes() == 6);
    REQUIRE(q.head() != nullptr);
    CHECK(q.head()->seq == 1);
    REQUIRE(q.popAccepted());
    CHECK(q.head()->seq == 2);
    CHECK(q.bytes() == 2);
    CHECK(q.pushed() == 2);
    CHECK(q.accepted() == 1);
}

TEST_CASE("packet queue: full queue retains head packet byte-for-byte") {
    player::PacketQueue q(player::QueueLimits{2, 1024});
    REQUIRE(q.push(makePacket(player::StreamKind::Video, 0, "first", 10)) == player::PushResult::Ok);
    const std::string* headData = q.head()->data.get();
    REQUIRE(q.push(makePacket(player::StreamKind::Video, 100, "second", 11)) == player::PushResult::Ok);
    // BufferFull path: producer retries later with identical packet.
    CHECK(q.push(makePacket(player::StreamKind::Video, 200, "third", 12)) == player::PushResult::FullPackets);
    REQUIRE(q.head() != nullptr);
    CHECK(q.head()->seq == 10);
    CHECK(q.head()->data.get() == headData); // same immutable buffer
    CHECK(*q.head()->data == "first");
    CHECK(q.rejected() == 1);
}

TEST_CASE("packet queue: byte bound enforced") {
    player::PacketQueue q(player::QueueLimits{100, 5});
    REQUIRE(q.push(makePacket(player::StreamKind::Audio, 0, "12345", 1)) == player::PushResult::Ok);
    CHECK(q.push(makePacket(player::StreamKind::Audio, 1, "x", 2)) == player::PushResult::FullBytes);
    CHECK(q.size() == 1);
}

TEST_CASE("packet queue: memory bound is independent of presentation pacing") {
    // The queue is a memory bound, not a pacing gate: a 30 s first timestamp
    // is stored like any other packet (the scheduler owns feed-ahead).
    player::PacketQueue q(player::QueueLimits{100, 1 << 20});
    CHECK(q.push(makePacket(player::StreamKind::Video, 30000000000LL, "v", 1)) == player::PushResult::Ok);
    CHECK(q.size() == 1);
}

TEST_CASE("packet queue: producer mutating source bytes cannot affect queued packet") {
    std::string source = "original";
    player::Packet p;
    p.kind = player::StreamKind::Audio;
    p.data = std::make_shared<const std::string>(source);
    player::PacketQueue q;
    REQUIRE(q.push(std::move(p)) == player::PushResult::Ok);
    source.assign("MUTATED!");
    REQUIRE(q.head() != nullptr);
    CHECK(*q.head()->data == "original");
}

TEST_CASE("packet queue: rejected push leaves the packet intact for retry") {
    // Producer keeps ownership on rejection (FullPackets/FullBytes) so the
    // identical packet can be retried later.
    player::PacketQueue q(player::QueueLimits{1, 1024});
    REQUIRE(q.push(makePacket(player::StreamKind::Video, 0, "first", 1)) == player::PushResult::Ok);
    player::Packet second = makePacket(player::StreamKind::Video, 100, "second", 2);
    CHECK(q.push(std::move(second)) == player::PushResult::FullPackets);
    REQUIRE(second.data != nullptr);
    CHECK(*second.data == "second");
    CHECK(second.seq == 2);
}

TEST_CASE("feed scheduler: sustains lead at UI cadences for video and audio rates") {
    // DTS-like audio (46.875 pkt/s and 93.75 pkt/s) plus 24/60 fps video at
    // irregular UI intervals. The old one-packet-per-wake loop needs more
    // iterations than the UI offers; the bounded pump must not starve.
    const int64_t uiIntervals[] = {8, 12, 16, 25, 50}; // ms
    const int64_t videoIntervals[] = {1000000000LL / 24, 1000000000LL / 60};
    const int64_t audioIntervals[] = {1000000000LL * 32 / 1500, 1000000000LL * 16 / 1500}; // 46.875 / 93.75 pkt/s
    const int64_t durationNs = 6LL * 1000 * 1000 * 1000;
    for (const int64_t uiMs : uiIntervals) {
        for (const int64_t videoNs : videoIntervals) {
            for (const int64_t audioNs : audioIntervals) {
                CAPTURE(uiMs);
                CAPTURE(videoNs);
                CAPTURE(audioNs);
                const TraceResult r = runTrace(uiMs * 1000000, durationNs, audioNs, videoNs);
                // Everything older than the 1.6 s look-ahead window was accepted.
                const int64_t settledNs = durationNs - 2LL * 1000 * 1000 * 1000;
                CHECK(r.acceptedVideo >= (uint64_t)(settledNs / videoNs));
                CHECK(r.acceptedAudio >= (uint64_t)(settledNs / audioNs));
                // Stable positive lead after startup, never starving.
                CHECK(r.minVideoLeadNs >= 0);
                CHECK(r.minAudioLeadNs >= 0);
                // Bounded queues.
                CHECK(r.maxVideoQueue <= 256);
                CHECK(r.maxAudioQueue <= 256);
            }
        }
    }
}

TEST_CASE("feed scheduler: reordered video keeps decode order, end timestamp is not the last PTS") {
    player::PacketQueue videoQ, audioQ;
    player::FeedScheduler sched;
    sched.onPresentation(0);
    const int64_t ptsMs[] = {0, 167, 84, 42}; // HEVC decode order
    for (size_t i = 0; i < 4; ++i) {
        player::Packet p = makePacket(player::StreamKind::Video, ptsMs[i] * 1000000, "v", i + 1);
        p.durationNs = 42000000;
        REQUIRE(videoQ.push(std::move(p)) == player::PushResult::Ok);
    }
    std::vector<uint64_t> fed;
    sched.pump(0, videoQ, audioQ, [&](player::FeedChoice, const player::Packet& p) {
        fed.push_back(p.seq);
        player::FeedOutcome out;
        out.elapsedNs = 1000;
        out.attempt = player::FeedAttempt::Accepted;
        return out;
    });
    CHECK(fed == std::vector<uint64_t>{1, 2, 3, 4}); // decode order preserved
    CHECK(sched.lastAcceptedPtsNs(player::StreamKind::Video) == 42000000);
    CHECK(sched.acceptedEndNs(player::StreamKind::Video) == 167000000 + 42000000);
}

TEST_CASE("feed scheduler: BufferFull backs off only the refused stream and retains head") {
    player::PacketQueue videoQ, audioQ;
    player::FeedScheduler sched;
    sched.onPresentation(0);
    for (uint64_t i = 1; i <= 40; ++i) {
        REQUIRE(videoQ.push(makePacket(player::StreamKind::Video, (int64_t)(i - 1) * 40000000, "v", i)) ==
                player::PushResult::Ok);
        REQUIRE(audioQ.push(makePacket(player::StreamKind::Audio, (int64_t)(i - 1) * 20000000, "a", i)) ==
                player::PushResult::Ok);
    }
    const player::Packet* videoHead = videoQ.head();
    const std::string* videoData = videoHead->data.get();
    FakePipe pipe;
    pipe.videoRefusalsLeft = 1;
    const player::FeedPumpResult r = sched.pump(0, videoQ, audioQ, pipe);
    CHECK(r.refused == 1);
    CHECK(pipe.videoFed.empty());
    CHECK(!pipe.audioFed.empty()); // the other stream progressed
    REQUIRE(videoQ.head() != nullptr);
    CHECK(videoQ.head()->seq == 1);            // identical head retained
    CHECK(videoQ.head()->data.get() == videoData);
    // Only the video stream is backed off; with audio gone the next wake is
    // the backoff deadline, not the UI tick.
    audioQ.clear();
    const int64_t delayNs = sched.nextWakeDelayNs(0, videoQ, audioQ);
    CHECK(delayNs > 0);
    CHECK(delayNs <= 4LL * 1000 * 1000);
    // After the backoff the same head is retried and accepted.
    pipe.videoRefusalsLeft = 0;
    const player::FeedPumpResult r2 = sched.pump(4LL * 1000 * 1000, videoQ, audioQ, pipe);
    CHECK(r2.accepted >= 1);
    CHECK(pipe.videoFed.front() == 1);
}

TEST_CASE("feed scheduler: first timestamp beyond the horizon does not deadlock") {
    player::PacketQueue videoQ, audioQ;
    player::FeedScheduler sched;
    sched.onPresentation(0); // stale/unknown zero must not be the clock
    REQUIRE(videoQ.push(makePacket(player::StreamKind::Video, 30000000000LL, "v", 1)) ==
            player::PushResult::Ok);
    const player::FeedPumpResult r =
        sched.pump(0, videoQ, audioQ, [](player::FeedChoice, const player::Packet&) {
            player::FeedOutcome out;
            out.elapsedNs = 1000;
            out.attempt = player::FeedAttempt::Accepted;
            return out;
        });
    CHECK(r.accepted == 1);
    CHECK(sched.acceptedEndNs(player::StreamKind::Video) == 30000000000LL);
}

TEST_CASE("feed scheduler: seek rebases accepted state on the new segment") {
    player::PacketQueue videoQ, audioQ;
    player::FeedScheduler sched;
    sched.onPresentation(0);
    for (uint64_t i = 1; i <= 5; ++i)
        REQUIRE(videoQ.push(makePacket(player::StreamKind::Video, (int64_t)i * 40000000, "v", i)) ==
                player::PushResult::Ok);
    FakePipe pipe;
    sched.pump(0, videoQ, audioQ, pipe);
    REQUIRE(sched.hasAccepted(player::StreamKind::Video));

    videoQ.clear();
    sched.onSeek();
    sched.onPresentation(1000000000LL); // stale pre-seek sample
    REQUIRE(videoQ.push(makePacket(player::StreamKind::Video, 60000000000LL, "v", 100)) ==
            player::PushResult::Ok);
    REQUIRE(videoQ.push(makePacket(player::StreamKind::Video, 60040000000LL, "v", 101)) ==
            player::PushResult::Ok);
    const player::FeedPumpResult r = sched.pump(2000000000LL, videoQ, audioQ, pipe);
    CHECK(r.accepted == 2); // new base 60 s is ahead of the stale presentation
    CHECK(sched.acceptedEndNs(player::StreamKind::Video) >= 60000000000LL);
    CHECK(sched.nextWakeDelayNs(2000000000LL, videoQ, audioQ) == 16000000LL); // empty: UI tick
}

TEST_CASE("feed scheduler: horizon bounds accepted media ahead of presentation") {
    player::PacketQueue videoQ(player::QueueLimits{1000, 1u << 20}), audioQ;
    player::FeedScheduler sched;
    sched.onPresentation(0);
    for (uint64_t i = 0; i < 300; ++i) {
        player::Packet p = makePacket(player::StreamKind::Video, (int64_t)i * 10000000, "v", i + 1);
        p.durationNs = 10000000;
        REQUIRE(videoQ.push(std::move(p)) == player::PushResult::Ok);
    }
    FakePipe pipe;
    for (int wake = 0; wake < 100; ++wake) sched.pump(0, videoQ, audioQ, pipe);
    CHECK(sched.acceptedEndNs(player::StreamKind::Video) <=
          1600000000LL + 10000000LL);
    CHECK(!videoQ.empty()); // retained, not dropped
    CHECK(sched.nextWakeDelayNs(0, videoQ, audioQ) == 16000000LL); // wait for presentation
}

TEST_CASE("feed scheduler: drain has nothing to submit and keeps accepted end") {
    player::PacketQueue videoQ, audioQ;
    player::FeedScheduler sched;
    sched.onPresentation(0);
    REQUIRE(videoQ.push(makePacket(player::StreamKind::Video, 0, "v", 1)) == player::PushResult::Ok);
    FakePipe pipe;
    sched.pump(0, videoQ, audioQ, pipe);
    const int64_t endNs = sched.acceptedEndNs(player::StreamKind::Video);
    CHECK(videoQ.empty());
    CHECK(sched.choose(1000000000LL, videoQ, audioQ) == player::FeedChoice::None);
    CHECK(sched.nextWakeDelayNs(1000000000LL, videoQ, audioQ) == 16000000LL);
    CHECK(sched.acceptedEndNs(player::StreamKind::Video) == endNs);
}

TEST_CASE("feed scheduler: demux EOF drains the retained queue as presentation advances") {
    // Integrated EOF: demux reads ahead while the feed is busy, the producer
    // then stops, playback keeps advancing and every retained packet must
    // still be accepted -- no stall, no dropped head.
    player::PacketQueue videoQ, audioQ;
    player::FeedScheduler sched;
    FakePipe pipe; // variable Feed costs
    MediaStream video{player::StreamKind::Video, 1000000000LL / 24};
    MediaStream audio{player::StreamKind::Audio, 1000000000LL * 32 / 1500};
    const int64_t lookAheadNs = 1600LL * 1000 * 1000;
    int64_t nowNs = 0;
    const int64_t eofNs = 2LL * 1000 * 1000 * 1000;
    for (; nowNs < eofNs; nowNs += 16000000) {
        while (video.nextPtsNs <= nowNs + lookAheadNs &&
               videoQ.push(nextPacket(video)) == player::PushResult::Ok) {
        }
        while (audio.nextPtsNs <= nowNs + lookAheadNs &&
               audioQ.push(nextPacket(audio)) == player::PushResult::Ok) {
        }
    }
    REQUIRE(!videoQ.empty()); // EOF with a real backlog still retained
    sched.onPresentation(0);
    int guard = 0;
    while ((videoQ.head() || audioQ.head()) && guard++ < 10000) {
        nowNs += 16000000;
        sched.onPresentation(nowNs);
        sched.pump(nowNs, videoQ, audioQ, pipe);
    }
    CHECK(guard < 10000); // bounded: no infinite drain loop
    CHECK(videoQ.empty());
    CHECK(audioQ.empty());
    CHECK(sched.acceptedEndNs(player::StreamKind::Video) > 0);
}

TEST_CASE("feed scheduler: switch reprimes the new track near presentation, not the old base") {
    // A switched track restarts while the old track's base (20 s) is still the
    // shared clock. Reprime must rebase on presentation, or the new track at
    // 10 s looks infinitely behind and bursts to the queue caps.
    player::PacketQueue videoQ, audioQ;
    player::FeedScheduler sched;
    const int64_t second = 1000LL * 1000 * 1000;
    sched.onPresentation(5 * second);
    REQUIRE(audioQ.push(timedPacket(player::StreamKind::Audio, 20 * second, 32000000, 1)) ==
            player::PushResult::Ok);
    sched.pump(5 * second, videoQ, audioQ, acceptFeed);
    REQUIRE(sched.hasAccepted(player::StreamKind::Audio));
    const uint64_t acceptedBase = audioQ.accepted();

    sched.onStreamReprime(player::StreamKind::Audio, 5 * second);
    for (uint64_t i = 0; i < 100; ++i)
        REQUIRE(audioQ.push(timedPacket(player::StreamKind::Audio,
                                        10 * second + (int64_t)i * 32000000, 32000000,
                                        100 + i)) == player::PushResult::Ok);
    for (int wake = 0; wake < 100; ++wake) sched.pump(5 * second, videoQ, audioQ, acceptFeed);
    // Exactly the one allowed first packet: the horizon is measured from 5 s.
    CHECK(audioQ.accepted() - acceptedBase == 1);
    CHECK_FALSE(audioQ.empty());
}

TEST_CASE("feed scheduler: preroll escape stays until the watchdog clears it") {
    player::PacketQueue videoQ, audioQ;
    player::FeedScheduler sched;
    sched.onPresentation(0);
    for (uint64_t i = 0; i < 100; ++i)
        REQUIRE(videoQ.push(timedPacket(player::StreamKind::Video, (int64_t)i * 40000000,
                                       40000000, i + 1)) == player::PushResult::Ok);
    FakePipe pipe;
    size_t previous = 0;
    while (true) { // feed to the horizon
        sched.pump(0, videoQ, audioQ, pipe);
        if (pipe.videoFed.size() == previous) break;
        previous = pipe.videoFed.size();
    }
    CHECK(previous > 0);
    CHECK_FALSE(videoQ.empty());
    // The watchdog's escape is mirrored in: the horizon stops bounding feed.
    sched.setPrerollEscape(true);
    sched.pump(0, videoQ, audioQ, pipe);
    CHECK(pipe.videoFed.size() > previous);
    previous = pipe.videoFed.size();
    // It survives across pumps until the watchdog clears it (no frame-count
    // shortcut here).
    sched.pump(0, videoQ, audioQ, pipe);
    CHECK(pipe.videoFed.size() > previous);
    sched.setPrerollEscape(false);
    previous = pipe.videoFed.size();
    sched.pump(0, videoQ, audioQ, pipe);
    CHECK(pipe.videoFed.size() == previous);
}

TEST_CASE("feed scheduler: min lead and refusals are reported per stream") {
    player::PacketQueue videoQ, audioQ;
    player::FeedScheduler sched;
    sched.onPresentation(0);
    REQUIRE(videoQ.push(timedPacket(player::StreamKind::Video, 1000000000, 40000000, 1)) ==
            player::PushResult::Ok);
    FakePipe pipe;
    sched.pump(0, videoQ, audioQ, pipe);
    // The first accepted timestamp defines the clock, so the sampled lead is
    // just the packet duration at that point.
    CHECK(sched.minLeadNs(player::StreamKind::Video) == 40000000);
    CHECK(sched.refusals(player::StreamKind::Video) == 0);

    REQUIRE(videoQ.push(timedPacket(player::StreamKind::Video, 2000000000, 40000000, 2)) ==
            player::PushResult::Ok);
    pipe.videoRefusalsLeft = 1;
    sched.pump(0, videoQ, audioQ, pipe);
    CHECK(sched.refusals(player::StreamKind::Video) == 1);
    CHECK(sched.refusals(player::StreamKind::Audio) == 0);

    // Presentation jumps past the accepted end: the sampled lead is negative.
    sched.onPresentation(3000000000);
    sched.pump(3000000000, videoQ, audioQ, pipe);
    CHECK(sched.minLeadNs(player::StreamKind::Video) ==
          (2000000000 + 40000000) - 3000000000);
}

TEST_CASE("progress watchdog: accepted packets cannot postpone the first-frame deadline") {
    player::ProgressWatchdog wd;
    const int64_t ms = 1000000;
    wd.reset(0);
    uint64_t accepted = 0;
    player::WatchdogAction action = player::WatchdogAction::None;
    for (int64_t t = 0; t <= 5000 * ms; t += 500 * ms) {
        action = wd.tick(t, true, 0, ++accepted); // packets keep being accepted
        if (t < 5000 * ms) CHECK(action == player::WatchdogAction::None);
    }
    CHECK(action == player::WatchdogAction::PrerollEscape);
    CHECK(wd.prerollEscape());
    // The escape is bounded even while packets keep being accepted.
    CHECK(wd.tick(5000 * ms + 4999 * ms, true, 0, ++accepted) == player::WatchdogAction::None);
    CHECK(wd.tick(5000 * ms + 5000 * ms, true, 0, ++accepted) == player::WatchdogAction::Fail);
}

TEST_CASE("progress watchdog: frame callback clears the escape and arms the no-progress timeout") {
    player::ProgressWatchdog wd;
    const int64_t ms = 1000000;
    wd.reset(0);
    CHECK(wd.tick(5000 * ms, true, 0, 10) == player::WatchdogAction::PrerollEscape);
    CHECK(wd.tick(6000 * ms, true, 1, 10) == player::WatchdogAction::None); // FRAMEREADY callback
    CHECK_FALSE(wd.prerollEscape());
    CHECK(wd.tick(6000 * ms + 14999 * ms, true, 1, 10) == player::WatchdogAction::None);
    CHECK(wd.tick(6000 * ms + 15000 * ms, true, 1, 10) == player::WatchdogAction::Fail);
}

TEST_CASE("progress watchdog: drain/EOS transition disarms it") {
    player::ProgressWatchdog wd;
    const int64_t ms = 1000000;
    wd.reset(0);
    CHECK(wd.tick(5000 * ms, true, 0, 10) == player::WatchdogAction::PrerollEscape);
    wd.disarm(); // stage moved to drain; the EOS timeout owns the run
    CHECK(wd.tick(60000 * ms, true, 0, 10) == player::WatchdogAction::None);
}

TEST_CASE("progress watchdog: pre-seek cumulative frames do not cancel the escape") {
    // The loop mirrors the watchdog's escape into the scheduler. Clearing it
    // on `frameReady > 0` cancelled the escape after one pump even though no
    // new frame arrived: the counter is cumulative across a seek.
    player::ProgressWatchdog wd;
    const int64_t ms = 1000000;
    uint64_t frames = 12; // frames from before the seek
    uint64_t accepted = 0;
    wd.reset(0, frames, accepted);
    CHECK(wd.tick(5000 * ms, true, frames, ++accepted) == player::WatchdogAction::PrerollEscape);
    CHECK(wd.prerollEscape());
    // The next pump sees the same cumulative count: the escape survives.
    CHECK(wd.tick(5100 * ms, true, frames, ++accepted) == player::WatchdogAction::None);
    CHECK(wd.prerollEscape());
    // Only a genuinely new frame ends the preroll phase.
    CHECK(wd.tick(5200 * ms, true, frames + 1, ++accepted) == player::WatchdogAction::None);
    CHECK_FALSE(wd.prerollEscape());
}

TEST_CASE("watchdog -> drain handoff: production transition with a delayed old EOS callback") {
    // Drives the production DrainHandoff on a fake clock: the watchdog is
    // ticked until its bounded preroll escape fires, then the stage 1 -> 2
    // handoff releases it. No local stage machine and no manual disarm.
    const int64_t ms = 1000000;
    player::DrainHandoff handoff;
    player::EosTracker eos;
    handoff.reset(0);
    uint64_t accepted = 0;
    int64_t t = 0;
    while (!handoff.prerollEscape()) {
        REQUIRE(handoff.feedTick(t * ms, true, 0, ++accepted) != player::WatchdogAction::Fail);
        t += 100;
        REQUIRE(t <= 20000);
    }
    handoff.enterDrain();
    CHECK(handoff.draining());
    // The watchdog no longer owns the run: long past its deadline the drain
    // stage cannot be failed by it.
    CHECK(handoff.feedTick(60000 * ms, true, 0, accepted) == player::WatchdogAction::None);

    // A request from the old generation is still in flight when drain starts.
    eos.reset(1);
    REQUIRE(eos.request() == 1);
    eos.reset(2); // flush/load boundary before the next request
    CHECK(handoff.drainTick(!eos.quiescent(), 0) == player::EosDrainPolicy::Action::WaitQuiescence);
    // A new-segment frame is not proof that the old callback is gone.
    eos.quiesceSegment();
    CHECK(handoff.drainTick(!eos.quiescent(), 0) == player::EosDrainPolicy::Action::WaitQuiescence);
    CHECK(eos.request() == 0);
    // The delayed callback is consumed: but a duplicate can follow it, so
    // only teardown proves the old callback context is gone.
    CHECK_FALSE(eos.onCallback());
    CHECK(eos.hardFenced());
    CHECK(eos.request() == 0);
    CHECK(handoff.drainTick(!eos.quiescent(), 0) == player::EosDrainPolicy::Action::WaitQuiescence);
    eos.quiesceTeardown(); // UNLOADCOMPLETED: the only isolation proof
    CHECK(handoff.drainTick(!eos.quiescent(), 0) == player::EosDrainPolicy::Action::Send);
    // A pushEos refused by the fence never reached the firmware: no retry.
    CHECK(handoff.onPushFailed(false) == player::EosDrainPolicy::Action::WaitQuiescence);
    CHECK(handoff.abiAttempts() == 0);
    REQUIRE(eos.request() == 2);
    CHECK(eos.onCallback());
    CHECK(eos.completed() == 2);
    CHECK(eos.completedGeneration() == 2);
}

TEST_CASE("seek setup fence: closed through the demux seek, open only on confirmed setup") {
    player::SeekSetup seek;
    CHECK_FALSE(seek.fenced()); // idle: no seek in progress
    seek.onFlush();             // flush invalidates the old segment
    CHECK(seek.fenced());
    // Demux seek window: the fence is closed even before the sequence is armed.
    CHECK(seek.onVideoFeed() == player::SeekSetup::Action::None);
    seek.arm(); // demux repositioned
    CHECK(seek.onVideoFeed() == player::SeekSetup::Action::ApplySequence);
    seek.onSequenceResult(true, false, true); // segment event deferred: still fenced
    CHECK(seek.fenced());
    CHECK(seek.deferred());
    CHECK(seek.onVideoFeed() == player::SeekSetup::Action::RetrySegment);
    seek.onRetryResult(true, true); // confirmed
    CHECK_FALSE(seek.fenced());
    CHECK(seek.confirmed());
    CHECK(seek.onVideoFeed() == player::SeekSetup::Action::None);
}

TEST_CASE("seek setup fence: segment success alone never opens the fence") {
    player::SeekSetup seek;
    seek.onFlush();
    seek.arm();
    CHECK(seek.onVideoFeed() == player::SeekSetup::Action::ApplySequence);
    // setTimeToDecode failed while the segment event succeeded: not a landing.
    seek.onSequenceResult(false, true, false);
    CHECK(seek.fenced());
    CHECK(seek.failed());
    CHECK_FALSE(seek.confirmed());
}

TEST_CASE("seek setup fence: deferred retry requires both operations") {
    player::SeekSetup seek;
    seek.onFlush();
    seek.arm();
    seek.onVideoFeed();
    seek.onSequenceResult(false, false, true); // both deferred/failed: retry
    CHECK(seek.deferred());
    CHECK(seek.fenced());
    seek.onRetryResult(false, true); // segment retried, decode setup still failed
    CHECK(seek.fenced());
    CHECK(seek.failed());
    CHECK_FALSE(seek.confirmed());
}

TEST_CASE("seek setup fence: a failed segment event never opens the fence") {
    player::SeekSetup seek;
    seek.onFlush();
    seek.arm();
    CHECK(seek.onVideoFeed() == player::SeekSetup::Action::ApplySequence);
    seek.onSequenceResult(true, false, false);
    CHECK(seek.fenced());
    CHECK(seek.failed());
    CHECK(seek.onVideoFeed() == player::SeekSetup::Action::None);
    // A later flush starts a new seek; the old failure does not leak into it.
    seek.onFlush();
    seek.arm();
    CHECK(seek.onVideoFeed() == player::SeekSetup::Action::ApplySequence);
    seek.onSequenceResult(true, true, false);
    CHECK_FALSE(seek.fenced());
}

TEST_CASE("seek setup fence: a Load clears a stale seek state") {
    player::SeekSetup seek;
    seek.onFlush();
    seek.arm();
    seek.onVideoFeed();
    seek.onSequenceResult(true, false, false);
    CHECK(seek.fenced());
    seek.onLoad(); // new pipeline instance: no seek is in progress
    CHECK_FALSE(seek.fenced());
}

TEST_CASE("progress watchdog: seek baseline is not mistaken for a fresh frame") {
    player::ProgressWatchdog wd;
    const int64_t ms = 1000000;
    wd.reset(0);
    CHECK(wd.tick(1000 * ms, true, 5, 50) == player::WatchdogAction::None); // old segment counters
    // Seek rebases on the cumulative counters (they never reset) and
    // restarts the deadline; the old count must not count as a new frame.
    wd.reset(1000 * ms, 5, 50);
    CHECK(wd.tick(6000 * ms, true, 5, 50) == player::WatchdogAction::PrerollEscape);
}

TEST_CASE("progress watchdog: seek reset restarts the absolute deadline") {
    player::ProgressWatchdog wd;
    const int64_t ms = 1000000;
    wd.reset(0);
    CHECK(wd.tick(5000 * ms, true, 0, 10) == player::WatchdogAction::PrerollEscape);
    wd.reset(5000 * ms); // seek
    CHECK(wd.tick(9999 * ms, true, 0, 10) == player::WatchdogAction::None);
    CHECK(wd.tick(10000 * ms, true, 0, 10) == player::WatchdogAction::PrerollEscape);
}

TEST_CASE("eos tracker: settles one request, rejects duplicates and stale callbacks") {
    player::EosTracker eos;
    eos.reset(1);
    CHECK_FALSE(eos.onCallback()); // nothing requested: stale prior-segment EOS
    const uint64_t first = eos.request();
    CHECK(first == 1);
    CHECK(eos.pending() == first);
    CHECK(eos.pendingGeneration() == 1);
    CHECK(eos.onCallback());
    CHECK(eos.settled());
    CHECK(eos.completed() == first);
    CHECK(eos.completedGeneration() == 1);
    CHECK_FALSE(eos.onCallback()); // duplicate cannot re-settle
    CHECK(eos.completed() == first);

    // Flush/load fences the generation. A SETTLED callback may duplicate, and
    // only teardown proves it will not, so the rearm stays blocked.
    const uint64_t genBefore = eos.generation();
    eos.reset(genBefore + 1);
    CHECK(eos.generation() == genBefore + 1);
    CHECK(eos.hardFenced());
    CHECK(eos.request() == 0);
    CHECK_FALSE(eos.onCallback()); // late duplicate stays rejected
    CHECK_FALSE(eos.onCallback()); // consuming one proves nothing about the next
    CHECK(eos.request() == 0);
    eos.quiesceTeardown();
    const uint64_t second = eos.request();
    CHECK(second == first + 1);
    eos.cancel(second); // pushEOS reported failure
    CHECK_FALSE(eos.onCallback());
    const uint64_t third = eos.request();
    CHECK(eos.onCallback());
    CHECK(eos.completed() == third);
}

TEST_CASE("eos tracker: late prior-segment callback cannot settle a rearmed request") {
    player::EosTracker eos;
    eos.reset(1);
    CHECK(eos.request() == 1);
    CHECK(eos.pendingGeneration() == 1);
    eos.reset(2); // flush/load while request 1 was still in flight
    CHECK_FALSE(eos.quiescent());
    // No rearm before quiescence: the firmware event carries no request id.
    CHECK(eos.request() == 0);
    // The first callback after the fence is attributed to the old generation
    // and discarded.
    CHECK_FALSE(eos.onCallback());
    CHECK_FALSE(eos.settled());
    CHECK(eos.staleRejected() == 1);
    // Consuming one callback proves nothing: the old context is not isolated
    // and a duplicate may still arrive. Only teardown allows a rearm.
    CHECK(eos.hardFenced());
    CHECK(eos.request() == 0);
    eos.quiesceTeardown();
    CHECK(eos.request() == 2);
    CHECK(eos.pendingGeneration() == 2);
    CHECK(eos.onCallback());
    CHECK(eos.settled());
    CHECK(eos.completed() == 2);
    CHECK(eos.completedGeneration() == 2);
    CHECK_FALSE(eos.onCallback()); // duplicate cannot re-settle
}

TEST_CASE("eos tracker: an old duplicate after the consumed callback cannot arm a request") {
    // Reproduced with the wave-5 rule: reset -> consume the old callback ->
    // rearm -> the next old duplicate settled request 2. A duplicate is not
    // distinguishable from a genuine completion without an isolated callback
    // context, so the rearm itself must wait for teardown.
    player::EosTracker eos;
    eos.reset(1);
    REQUIRE(eos.request() == 1);
    eos.reset(2);
    CHECK_FALSE(eos.onCallback()); // the owed callback from request 1
    CHECK(eos.request() == 0);      // no request 2 to settle
    CHECK_FALSE(eos.onCallback()); // the old duplicate arrives: nothing to settle
    CHECK(eos.completed() == 0);
    CHECK(eos.staleRejected() == 2);
    eos.quiesceTeardown();
    REQUIRE(eos.request() == 2);
    CHECK(eos.onCallback());
    CHECK(eos.completed() == 2);
    CHECK(eos.completedGeneration() == 2);
}

TEST_CASE("eos tracker: an old duplicate after rearming is rejected by its load context") {
    // The registration context (one per Load) identifies the callback source:
    // after rearming, a duplicate from the prior Load's context is rejected
    // instead of settling request 2, and the genuine callback still settles it.
    player::EosTracker eos;
    eos.setCallbackContext(1);
    eos.reset(1);
    REQUIRE(eos.request() == 1);
    REQUIRE(eos.onCallbackFrom(1));
    eos.quiesceTeardown();
    eos.setCallbackContext(2);
    eos.reset(2);
    REQUIRE(eos.request() == 2);
    CHECK_FALSE(eos.onCallbackFrom(1)); // old context: stale, settles nothing
    CHECK(eos.completed() == 1);
    CHECK(eos.onCallbackFrom(2)); // genuine callback from the current context
    CHECK(eos.completed() == 2);
    CHECK(eos.completedGeneration() == 2);
    CHECK_FALSE(eos.onCallbackFrom(2)); // duplicate cannot re-settle
    CHECK(eos.requested() == 2);
}

TEST_CASE("eos tracker: a callback from an older load context cannot settle or clear the current EOS") {
    // An old UNLOADCOMPLETED/ENDOFSTREAM arrives after the next Load has
    // registered. It must be rejected by identity before it can clear the
    // current pending request or prove teardown for the current pipeline.
    player::EosTracker eos;
    eos.setCallbackContext(1);
    eos.reset(1);
    eos.setCallbackContext(2); // next Load registered
    eos.reset(2);
    REQUIRE(eos.request() == 1);
    CHECK_FALSE(eos.acceptsContext(1));
    CHECK(eos.acceptsContext(2));
    CHECK_FALSE(eos.onCallbackFrom(1)); // stale Load-1 event
    CHECK(eos.pending() == 1);          // the current pending EOS survives
    CHECK_FALSE(eos.settled());
    // The genuine callback from the current context still settles it.
    CHECK(eos.onCallbackFrom(2));
    CHECK(eos.completed() == 1);
}

TEST_CASE("eos tracker: a stale-context callback is not teardown proof") {
    player::EosTracker eos;
    eos.setCallbackContext(1);
    eos.reset(1);
    REQUIRE(eos.request() == 1);
    eos.reset(2);             // flush/load while request 1 is in flight
    eos.setCallbackContext(2); // next Load registered
    CHECK_FALSE(eos.onCallbackFrom(1)); // old Load's late callback
    CHECK(eos.hardFenced());           // still no rearm: nothing was proven
    CHECK(eos.request() == 0);
}

TEST_CASE("eos tracker: callback context is the Load registration, not the segment generation") {
    player::EosTracker eos;
    eos.setCallbackContext(7);
    eos.reset(7);
    eos.reset(8); // flush: the generation moves, the registration does not
    CHECK(eos.acceptsContext(7));
    CHECK_FALSE(eos.acceptsContext(8));
}

TEST_CASE("eos tracker: teardown proof outlives a callback and its duplicate") {
    // Reproduced: reset -> old callback -> duplicate -> teardown -> next load
    // stayed permanently hard-fenced because the pre-teardown callback count
    // outlived the teardown proof.
    player::EosTracker eos;
    eos.reset(1);
    REQUIRE(eos.request() == 1);
    eos.reset(2);                  // flush/load while request 1 is in flight
    CHECK_FALSE(eos.onCallback()); // the owed callback from request 1
    CHECK_FALSE(eos.onCallback()); // its duplicate
    eos.quiesceTeardown();          // UNLOADCOMPLETED: no callback can remain
    eos.reset(3);                  // next load
    CHECK_FALSE(eos.hardFenced());
    CHECK(eos.quiescent());
    REQUIRE(eos.request() == 2);
    CHECK(eos.onCallback());
    CHECK(eos.completed() == 2);
    CHECK(eos.completedGeneration() == 3);
}

TEST_CASE("eos tracker: a new-segment frame is not proof the old callback is gone") {
    // Reproduced: pending request 1 -> reset -> frame -> request 2 -> late EOS
    // settled request 2. A frame is ordering evidence, not isolation.
    player::EosTracker eos;
    eos.reset(1);
    REQUIRE(eos.request() == 1);
    eos.reset(2); // flush/load while request 1 was in flight
    eos.quiesceSegment(); // first accepted FRAMEREADY of the new segment
    CHECK_FALSE(eos.quiescent());
    CHECK(eos.request() == 0); // no request 2 before the owed callback
    CHECK_FALSE(eos.onCallback()); // the late EOS from request 1
    CHECK(eos.completed() == 0);   // it settles nothing
    // Still no request 2: the consumed callback may have a duplicate.
    CHECK(eos.request() == 0);
    eos.quiesceTeardown();
    REQUIRE(eos.request() == 2);
    CHECK(eos.onCallback());
    CHECK(eos.completed() == 2);
    CHECK(eos.completedGeneration() == 2);
}

TEST_CASE("eos tracker: unload preserves settled evidence and the next load can rearm") {
    player::EosTracker eos;
    eos.reset(1);
    REQUIRE(eos.request() == 1);
    REQUIRE(eos.onCallback());
    CHECK(eos.settled());
    eos.quiesceTeardown(); // UNLOADCOMPLETED: no callback can remain
    CHECK(eos.settled());  // evidence kept for the runner
    CHECK(eos.quiescent());
    eos.reset(2); // next load: teardown already proved isolation
    CHECK_FALSE(eos.hardFenced());
    CHECK(eos.quiescent());
    REQUIRE(eos.request() == 2);
    CHECK(eos.onCallback());
    CHECK(eos.completed() == 2);
    CHECK(eos.completedGeneration() == 2);
}

TEST_CASE("eos tracker: a duplicate after unload invalidates the teardown proof") {
    player::EosTracker eos;
    eos.reset(1);
    REQUIRE(eos.request() == 1);
    REQUIRE(eos.onCallback());
    eos.quiesceTeardown();
    CHECK_FALSE(eos.onCallback()); // contract says impossible, but it arrived
    eos.reset(2);
    CHECK(eos.hardFenced()); // cannot prove it will not happen again
    CHECK(eos.request() == 0);
}

TEST_CASE("eos tracker: reset without EOS activity in the generation does not fence") {
    player::EosTracker eos;
    eos.reset(1);
    CHECK(eos.quiescent());
    CHECK(eos.request() == 1);
    eos.cancel(1); // pushEOS reported failure: nothing is in flight
    eos.reset(2);
    CHECK(eos.quiescent());
    CHECK(eos.request() == 2);
    CHECK(eos.pendingGeneration() == 2);
    CHECK(eos.onCallback());
    CHECK(eos.completed() == 2);
    CHECK(eos.completedGeneration() == 2);
}

TEST_CASE("callback text: sanitizeUtf8 truncates on a boundary and replaces invalid bytes") {
    using player::sanitizeUtf8;
    CHECK(sanitizeUtf8("hello", 10) == "hello");
    CHECK(sanitizeUtf8("hello", 3) == "hel");
    // Truncation never splits a 2-byte sequence.
    CHECK(sanitizeUtf8("a\xC3\xA9z", 2) == "a");
    // Invalid lead byte and truncated tail -> U+FFFD.
    CHECK(sanitizeUtf8("a\xFFz", 16) == "a\xEF\xBF\xBDz");
    CHECK(sanitizeUtf8("a\xE2\x82", 16) == "a\xEF\xBF\xBD");
    // The replacement itself must fit the bound.
    CHECK(sanitizeUtf8("\xFF", 2) == "");
}

TEST_CASE("callback text: sanitizeUtf8 accepts only Unicode scalar values") {
    using player::sanitizeUtf8;
    const std::string rep = "\xEF\xBF\xBD"; // U+FFFD
    // Well-formed boundary scalars survive byte-for-byte.
    CHECK(sanitizeUtf8("\xC2\x80", 16) == "\xC2\x80");         // U+0080
    CHECK(sanitizeUtf8("\xE0\xA0\x80", 16) == "\xE0\xA0\x80"); // U+0800
    CHECK(sanitizeUtf8("\xED\x9F\xBF", 16) == "\xED\x9F\xBF"); // U+D7FF
    CHECK(sanitizeUtf8("\xEE\x80\x80", 16) == "\xEE\x80\x80"); // U+E000
    CHECK(sanitizeUtf8("\xF4\x8F\xBF\xBF", 16) == "\xF4\x8F\xBF\xBF"); // U+10FFFF
    // Overlong encodings: continuation bytes are fine, the scalar is not.
    CHECK(sanitizeUtf8("\xC0\xAF", 16) == rep + rep);
    CHECK(sanitizeUtf8("\xE0\x80\xAF", 16) == rep + rep + rep);
    CHECK(sanitizeUtf8("\xF0\x80\x80\xAF", 16) == rep + rep + rep + rep);
    // UTF-16 surrogates are not scalars.
    CHECK(sanitizeUtf8("\xED\xA0\x80", 16) == rep + rep + rep); // U+D800
    CHECK(sanitizeUtf8("\xED\xBF\xBF", 16) == rep + rep + rep); // U+DFFF
    // Beyond U+10FFFF (and the F5..FF leads that can only exceed it).
    CHECK(sanitizeUtf8("\xF4\x90\x80\x80", 16) == rep + rep + rep + rep);
    CHECK(sanitizeUtf8("\xF5\x80\x80\x80", 16) == rep + rep + rep + rep);
}

TEST_CASE("callback gap: timestamped when the callback arrives") {
    player::CallbackGap gap;
    gap.observe(1000);
    gap.observe(1080);
    gap.observe(1090);
    CHECK(gap.maxGapMs() == 80);
    gap.observe(1200);
    CHECK(gap.maxGapMs() == 110);
    gap.observe(1199); // a non-monotonic sample cannot lower the maximum
    CHECK(gap.maxGapMs() == 110);
}

TEST_CASE("pipeline stats json: invalid callback text cannot throw") {
    player::PipelineStats st;
    st.lastError = std::string("bad \xFF\xFE");
    st.firstError = std::string("cut \xE2\x82");
    st.lastEvent = std::string("ev \xF0\x28\x8C\x28");
    st.recentEvents.push_back(std::string("trunc \xE2\x82"));
    player::PipelineEvent rec;
    rec.seq = 7;
    rec.timestampMs = 1234;
    rec.generation = 2;
    rec.type = "FRAMEREADY";
    rec.numValue = 42;
    rec.text = std::string("bad \xFF");
    st.recentEventRecords.push_back(rec);
    std::string out;
    CHECK_NOTHROW(out = player::pipelineStatsJson(st));
    const auto j = nlohmann::json::parse(out);
    CHECK(j["lastError"].is_string());
    CHECK(j["firstError"].is_string());
    CHECK(j["recentEvents"].is_array());
    REQUIRE(j["recentEventRecords"].size() == 1);
    CHECK(j["recentEventRecords"][0]["seq"] == 7);
    CHECK(j["recentEventRecords"][0]["generation"] == 2);
    CHECK(j["recentEventRecords"][0]["type"] == "FRAMEREADY");
    CHECK(j["recentEventRecords"][0]["numValue"] == 42);
}

TEST_CASE("pipeline stats json: playingObserved is independent of Play acceptance") {
    player::PipelineStats st;
    auto j = nlohmann::json::parse(player::pipelineStatsJson(st));
    CHECK(j["playAccepted"] == false);
    CHECK(j["playingObserved"] == false);
    // The TV reported PLAYING before Play() was accepted: the observation is
    // still evidence, and it is not the same fact as acceptance.
    st.playingObserved = true;
    st.playAccepted = false;
    j = nlohmann::json::parse(player::pipelineStatsJson(st));
    CHECK(j["playingObserved"] == true);
    CHECK(j["playAccepted"] == false);
    // Play() accepted but no PLAYING callback observed yet.
    st.playingObserved = false;
    st.playAccepted = true;
    j = nlohmann::json::parse(player::pipelineStatsJson(st));
    CHECK(j["playingObserved"] == false);
    CHECK(j["playAccepted"] == true);
}

TEST_CASE("pipeline stats json: EOS evidence is keyed by generation and request") {
    player::PipelineStats st;
    st.eosRequested = 2;
    st.eosCompleted = 1;
    st.eosPending = 2;
    st.eosPendingGeneration = 3;
    st.eosSettledRequest = 1;
    st.eosSettledGeneration = 2;
    st.eosCallbacks = 2;
    st.eosStaleRejected = 1;
    st.eosHardFenced = true;
    st.eosSettled = false;
    st.eosRearmBlocked = true;
    st.fencedFrames = 4;
    st.staleCallbacks = 3;
    const auto j = nlohmann::json::parse(player::pipelineStatsJson(st));
    // A pending request 2 in generation 3 is never settled by the completion
    // of request 1 in generation 2.
    CHECK(j["eosRequested"] == 2);
    CHECK(j["eosCompleted"] == 1);
    CHECK(j["eosPending"] == 2);
    CHECK(j["eosPendingGeneration"] == 3);
    CHECK(j["eosSettledRequest"] == 1);
    CHECK(j["eosSettledGeneration"] == 2);
    CHECK(j["eosCallbacks"] == 2);
    CHECK(j["eosStaleRejected"] == 1);
    CHECK(j["eosHardFenced"] == true);
    CHECK(j["eosSettled"] == false);
    CHECK(j["eosRearmBlocked"] == true);
    CHECK(j["fencedFrames"] == 4);
    CHECK(j["staleCallbacks"] == 3);
}

TEST_CASE("pipeline stats json: presentation validity is explicit") {
    player::PipelineStats st;
    auto j = nlohmann::json::parse(player::pipelineStatsJson(st));
    // No FRAMEREADY yet: unavailable, not a substituted -1.
    CHECK(j["presentationPtsNs"].is_null());
    // A negative media timestamp is a legitimate value once published.
    st.hasPresentationPts = true;
    st.presentationPtsNs = -40000000;
    j = nlohmann::json::parse(player::pipelineStatsJson(st));
    CHECK(j["presentationPtsNs"] == -40000000);
}

TEST_CASE("pipeline stats json: last fed timestamps have explicit validity") {
    player::PipelineStats st;
    auto j = nlohmann::json::parse(player::pipelineStatsJson(st));
    // Nothing fed yet: unavailable, not a substituted -1.
    CHECK(j["lastFedVideoPtsNs"].is_null());
    CHECK(j["lastFedAudioPtsNs"].is_null());
    // AAC priming can put a packet before zero: a valid negative PTS is a
    // value, and even -1 is legal once validity is explicit.
    st.hasLastFedAudioPts = true;
    st.lastFedAudioPtsNs = -1024000;
    st.hasLastFedVideoPts = true;
    st.lastFedVideoPtsNs = -1;
    j = nlohmann::json::parse(player::pipelineStatsJson(st));
    CHECK(j["lastFedAudioPtsNs"] == -1024000);
    CHECK(j["lastFedVideoPtsNs"] == -1);
}

TEST_CASE("feed scheduler: no presentation callback stays bounded, never deadlocks") {
    // The pipeline may never deliver a clock callback: the first accepted
    // segment timestamp is the clock, the horizon bounds the feed and the
    // wake delay waits for presentation instead of spinning.
    player::PacketQueue videoQ, audioQ;
    player::FeedScheduler sched; // onPresentation() deliberately never called
    FakePipe pipe;               // variable Feed costs
    for (uint64_t i = 0; i < 100; ++i) {
        player::Packet p = makePacket(player::StreamKind::Video, (int64_t)i * 40000000, "v", i + 1);
        p.durationNs = 40000000;
        REQUIRE(videoQ.push(std::move(p)) == player::PushResult::Ok);
    }
    for (int wake = 0; wake < 100; ++wake) sched.pump(0, videoQ, audioQ, pipe);
    REQUIRE(sched.hasAccepted(player::StreamKind::Video));
    CHECK(sched.acceptedEndNs(player::StreamKind::Video) <= 1600000000LL + 40000000LL);
    CHECK(!videoQ.empty()); // beyond the horizon: retained, not dropped
    CHECK(sched.nextWakeDelayNs(0, videoQ, audioQ) == 16000000LL); // wait for presentation
    const size_t fed = pipe.videoFed.size();
    sched.pump(0, videoQ, audioQ, pipe);
    CHECK(pipe.videoFed.size() == fed); // no progress, but no spin either
}

TEST_CASE("seek drain sequencing: eos waits until both required seeks complete") {
    using player::SeekDrainAction;
    // Not seek mode: EOS is never gated.
    CHECK(player::seekDrainAction(false, false, false, false, false) == SeekDrainAction::SendEos);
    // Seek 2 required: EOS stays deferred even when a landing is observed
    // before seek 2 was dispatched (the reproduced suppression).
    CHECK(player::seekDrainAction(true, true, false, false, false) == SeekDrainAction::WaitSeek2);
    CHECK(player::seekDrainAction(true, true, false, true, false) == SeekDrainAction::FireSeek2);
    // Seek 1 not dispatched yet: never fire seek 2 from a stale landing.
    CHECK(player::seekDrainAction(true, false, false, true, false) == SeekDrainAction::WaitSeek2);
    // Seek 2 dispatched is not seek 2 landed: EOS still waits for a fresh
    // second-segment presentation.
    CHECK(player::seekDrainAction(true, true, true, true, false) == SeekDrainAction::WaitSeek2);
    // Both seeks landed: EOS may proceed.
    CHECK(player::seekDrainAction(true, true, true, true, true) == SeekDrainAction::SendEos);
    CHECK(player::seekDrainAction(true, true, true, false, true) == SeekDrainAction::WaitSeek2);
}

TEST_CASE("seek landing latch: a seek-2 sample cannot un-prove seek 1") {
    player::SeekLanding landing;
    landing.reset();
    // The landing threshold is checked on a fresh seek-1 sample; a 333 ms
    // sample is not a 1 s landing.
    landing.observeSeek1(true, 333000000LL, 1000000000LL);
    CHECK_FALSE(landing.seek1Landed());
    landing.observeSeek1(true, 1200000000LL, 1000000000LL);
    CHECK(landing.seek1Landed());
    // Seek 2 lands at 333 ms: seek 1 stays latched (the reproduced blocker
    // was recomputing seek-1 landing from this seek-2 PTS).
    landing.observeSeek2(true);
    CHECK(landing.seek2Landed());
    CHECK(landing.seek1Landed());
    CHECK(player::seekDrainAction(true, true, true, landing.seek1Landed(),
                                  landing.seek2Landed()) == player::SeekDrainAction::SendEos);
    // The feed stage's frame-progress dispatch proof latches seek 1 too, and
    // a reset (seek-1 dispatch) clears both.
    landing.reset();
    CHECK_FALSE(landing.seek1Landed());
    CHECK_FALSE(landing.seek2Landed());
    landing.markSeek1();
    CHECK(landing.seek1Landed());
    landing.observeSeek2(false); // not a fresh second-segment sample
    CHECK_FALSE(landing.seek2Landed());
}

TEST_CASE("audio switch reprime window: only a latched in-window acceptance proves the switch") {
    player::SwitchReprimeWindow w;
    CHECK_FALSE(w.armed());
    CHECK_FALSE(w.staleAudio(-1000000000LL)); // unarmed: nothing is stale
    const int64_t s = 1000LL * 1000 * 1000;
    const int64_t near = player::SwitchReprimeWindow::kNearWindowNs;
    w.arm(10 * s);
    CHECK(w.armed());
    CHECK_FALSE(w.qualifyingAccepted());
    CHECK(w.staleAudio(2 * s)); // re-read from an early keyframe
    CHECK_FALSE(w.staleAudio(10 * s - near));
    // Both sides are bounded: 60s audio at a 10s switch is not evidence.
    CHECK_FALSE(w.acceptedNear(2 * s));
    CHECK(w.acceptedNear(10 * s - near));
    CHECK(w.acceptedNear(10 * s + near));
    CHECK_FALSE(w.acceptedNear(60 * s));
    // The qualifying packet latches: a later out-of-window acceptance must
    // not erase it.
    w.onAccepted(60 * s);
    CHECK_FALSE(w.qualifyingAccepted());
    w.onAccepted(10 * s);
    CHECK(w.qualifyingAccepted());
    w.onAccepted(60 * s);
    CHECK(w.qualifyingAccepted());
    w.settle();
    CHECK_FALSE(w.armed());
    CHECK_FALSE(w.qualifyingAccepted());
    CHECK_FALSE(w.staleAudio(0));
    w.arm(10 * s);
    CHECK_FALSE(w.qualifyingAccepted()); // a re-arm starts unlatched
}

TEST_CASE("eos drain policy: fence-blocked rearm waits without consuming ABI retries") {
    player::EosDrainPolicy policy;
    CHECK(policy.onTick(true, 0) == player::EosDrainPolicy::Action::WaitQuiescence);
    CHECK(policy.onTick(true, player::EosDrainPolicy::kQuiescenceTimeoutNs - 1) ==
          player::EosDrainPolicy::Action::WaitQuiescence);
    CHECK(policy.abiAttempts() == 0);
    // pushEos refused by the fence never reached the firmware: no retry.
    for (int i = 0; i < 10; ++i)
        CHECK(policy.onPushFailed(false) == player::EosDrainPolicy::Action::WaitQuiescence);
    CHECK(policy.abiAttempts() == 0);
    // Quiescent again: send.
    CHECK(policy.onTick(false, -1) == player::EosDrainPolicy::Action::Send);
    // A real ABI failure consumes the bounded retry budget.
    CHECK(policy.onPushFailed(true) == player::EosDrainPolicy::Action::Retry);
    CHECK(policy.onPushFailed(true) == player::EosDrainPolicy::Action::Retry);
    CHECK(policy.onPushFailed(true) == player::EosDrainPolicy::Action::Fail);
    CHECK(policy.abiAttempts() == 3);
    // Bounded quiescence has its own deadline.
    CHECK(policy.onTick(true, player::EosDrainPolicy::kQuiescenceTimeoutNs) ==
          player::EosDrainPolicy::Action::FailQuiescence);
}

namespace {

// The adapter's real callback state, as CallbackDispatch sees it: the tests
// drive the same dispatch the TARGET_WEBOS implementation delegates to.
struct DispatchFixture {
    std::mutex mutex;
    player::PipelineStats stats;
    player::EosTracker eos;
    player::SeekSetup seek;
    player::CallbackGap frameGap;
    uint64_t eventSeq = 0;
    bool playOk = false;
    bool playFailed = false;
    std::string pendingHdr;
    player::CallbackDispatch dispatch;

    DispatchFixture()
        : dispatch(player::CallbackDispatch::State{mutex, stats, eos, seek, frameGap, eventSeq,
                                                   playOk, playFailed, pendingHdr}) {}
    // One Load registration: the callback context the firmware delivers for it.
    void registerLoad(uint64_t context) {
        eos.setCallbackContext(context);
        eos.reset(context);
    }
};

player::CallbackDispatch::Actions dispatchEvent(DispatchFixture& f, uint64_t context,
                                               player::CallbackEvent event) {
    return f.dispatch.onEvent(context, event, 0, "EVENT", 0, "", 1000);
}

} // namespace

TEST_CASE("callback registry: a final unload proves only its own registration") {
    player::CallbackRegistry registry;
    const auto first = registry.add(1, nullptr);
    const auto second = registry.add(2, nullptr);
    // The final unload's UNLOADCOMPLETED is delivered for the current Load.
    auto secondRegistration = player::CallbackRegistry::acquire(second);
    REQUIRE(secondRegistration != nullptr);
    player::CallbackRegistry::proveTeardown(*secondRegistration);
    CHECK(registry.reclaimProven() == 1);
    CHECK(registry.size() == 1);
    CHECK(registry.unproven() == 1);
    // The earlier timed-out load's own late callback still proves it, and only
    // then is it reclaimed.
    auto firstRegistration = player::CallbackRegistry::acquire(first);
    REQUIRE(firstRegistration != nullptr);
    player::CallbackRegistry::proveTeardown(*firstRegistration);
    CHECK(registry.reclaimProven() == 0);
    CHECK(registry.size() == 0);
    CHECK(player::CallbackRegistry::acquire(first) == nullptr);
}

TEST_CASE("callback registry: a failed unload retains only unproven registrations") {
    const size_t baseline = player::CallbackRegistry::retainedSize();
    player::CallbackRegistry::Token lateToken = 0;
    {
        // The registry is destroyed before the late callbacks: in production
        // only the firmware's context token survives the adapter.
        player::CallbackRegistry registry;
        const auto provenToken = registry.add(1, nullptr);
        lateToken = registry.add(2, nullptr);
        auto proven = player::CallbackRegistry::acquire(provenToken);
        REQUIRE(proven != nullptr);
        player::CallbackRegistry::proveTeardown(*proven);
        // Failed final unload: nothing new is proven, but the earlier proof
        // still reclaims its registration instead of leaking every registration.
        CHECK(registry.reclaimProven() == 1);
        CHECK(registry.unproven() == 1);
    }
    // Adapter destruction: the unproven registration outlives it (a late
    // callback may still dereference it) instead of being freed.
    CHECK(player::CallbackRegistry::retainedSize() == baseline + 1);
    // A trampoline acquires shared ownership by the token the firmware holds
    // before touching the registration.
    auto acquired = player::CallbackRegistry::acquire(lateToken);
    REQUIRE(acquired != nullptr);
    // A late non-teardown callback is rejected without reclaiming anything.
    player::CallbackRegistry::onDisabledCallback(*acquired, false);
    CHECK(player::CallbackRegistry::retainedSize() == baseline + 1);
    // A late UNLOADCOMPLETED still proves teardown: the retained registration
    // is reclaimed, so the production path does not leak.
    player::CallbackRegistry::onDisabledCallback(*acquired, true);
    CHECK(player::CallbackRegistry::retainedSize() == baseline);
    // Release the shared ownership so the registration memory is free to be
    // reused, then register another load.
    acquired.reset();
    player::CallbackRegistry reuseRegistry;
    const auto freshToken = reuseRegistry.add(3, nullptr);
    auto fresh = player::CallbackRegistry::acquire(freshToken);
    REQUIRE(fresh != nullptr);
    // The OLD token still resolves to null even if the allocator handed the
    // new registration the same address: identity is the token, not the address.
    CHECK(player::CallbackRegistry::acquire(lateToken) == nullptr);
    CHECK(player::CallbackRegistry::acquire(freshToken).get() == fresh.get());
    player::CallbackRegistry::proveTeardown(*fresh);
    reuseRegistry.reclaimProven();
}

TEST_CASE("callback error: a retired registration cannot update current error statistics") {
    DispatchFixture f;
    f.registerLoad(1);
    f.registerLoad(2); // the current Load registration
    {
        std::lock_guard<std::mutex> lock(f.mutex);
        CHECK_FALSE(player::recordCallbackErrorIfCurrent(f.stats, f.eos, 1, "retired boom"));
    }
    CHECK(f.stats.errors == 0);
    CHECK(f.stats.lastError.empty());
    CHECK(f.stats.firstError.empty());
    {
        std::lock_guard<std::mutex> lock(f.mutex);
        CHECK(player::recordCallbackErrorIfCurrent(f.stats, f.eos, 2, "current boom"));
    }
    CHECK(f.stats.errors == 1);
    CHECK(f.stats.lastError == "current boom");
    CHECK(f.stats.firstError == "current boom");
}

TEST_CASE("callback dispatch: a stale UNLOADCOMPLETED cannot clear the new load's EOS or readiness") {
    DispatchFixture f;
    f.registerLoad(1);
    f.registerLoad(2); // the current Load registration
    REQUIRE(f.eos.request() == 1);
    f.stats.loaded = true;
    const uint64_t unloadBefore = f.stats.unloadCompleted;
    // A callback delivered for Load 1 after Load 2 registered.
    const auto actions = dispatchEvent(f, 1, player::CallbackEvent::UnloadCompleted);
    CHECK(actions.stale);
    CHECK(f.stats.staleCallbacks == 1);
    CHECK(f.stats.unloadCompleted == unloadBefore); // unload() is not satisfied
    CHECK(f.stats.loaded);                         // the new load's readiness survives
    CHECK(f.eos.pending() == 1);                    // the pending EOS survives
    CHECK_FALSE(f.eos.settled());
    // The genuine callback from the current context still processes.
    const auto current = dispatchEvent(f, 2, player::CallbackEvent::UnloadCompleted);
    CHECK_FALSE(current.stale);
    CHECK(f.stats.unloadCompleted == unloadBefore + 1);
    CHECK_FALSE(f.stats.loaded);
}

TEST_CASE("callback dispatch: a Play result that spanned a reload cannot overwrite the new load") {
    DispatchFixture f;
    f.registerLoad(1);
    const auto actions = dispatchEvent(f, 1, player::CallbackEvent::LoadCompleted);
    REQUIRE(actions.wantPlay);
    // Play() is in flight: the next Load registers before it returns.
    f.registerLoad(2);
    CHECK_FALSE(f.dispatch.commitPlay(1, true));
    CHECK_FALSE(f.playOk);
    CHECK_FALSE(f.stats.playing);
    CHECK_FALSE(f.stats.playAccepted);
    CHECK(f.stats.staleCallbacks == 1);
    // The new load's own callback still commits.
    CHECK(f.dispatch.commitPlay(2, true));
    CHECK(f.playOk);
    CHECK(f.stats.playing);
    CHECK(f.stats.playAccepted);
}

TEST_CASE("callback dispatch: an HDR result that spanned a reload is dropped") {
    DispatchFixture f;
    f.registerLoad(1);
    f.pendingHdr = "hdr-old";
    const auto actions = dispatchEvent(f, 1, player::CallbackEvent::LoadCompleted);
    REQUIRE(actions.wantHdr == "hdr-old");
    f.registerLoad(2);
    CHECK_FALSE(f.dispatch.commitHdr(1, actions.wantHdr, true, true));
    CHECK(f.stats.hdrInfoSent == 0);
    CHECK(f.stats.hdrInfoOk == 0);
    // A current callback commits normally.
    CHECK(f.dispatch.commitHdr(2, "hdr-new", true, true));
    CHECK(f.stats.hdrInfoSent == 1);
    CHECK(f.stats.hdrInfoOk == 1);
}

TEST_CASE("callback gate: disable refuses entry and drain waits for an entered callback") {
    player::CallbackGate gate;
    std::atomic<bool> entered{false};
    std::atomic<bool> release{false};
    std::thread callback([&] {
        entered = gate.enter();
        while (!release.load()) std::this_thread::yield();
        gate.leave();
    });
    while (!entered.load()) std::this_thread::yield();
    gate.disable();
    CHECK_FALSE(gate.enter()); // a new callback is refused
    std::atomic<bool> drained{false};
    std::thread drainer([&] {
        gate.drain();
        drained = true;
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK_FALSE(drained); // the entered callback is still inside the adapter
    release = true;
    drainer.join();
    callback.join();
    CHECK(drained);
    CHECK(gate.active() == 0);
}

TEST_CASE("callback gate: drain returns immediately when no callback is active") {
    player::CallbackGate gate;
    gate.disable();
    gate.drain();
    CHECK(gate.active() == 0);
}

TEST_CASE("callback gate: drain cannot return while leave still holds the gate") {
    // Teardown race: when leave() decrements before locking, drain() can
    // return (and the gate be destroyed) before leave() notifies. Under ASan a
    // premature destruction is a use-after-free on the drain mutex.
    for (int i = 0; i < 100; ++i) {
        auto gate = std::make_unique<player::CallbackGate>();
        player::CallbackGate* raw = gate.get();
        std::atomic<bool> entered{false};
        std::thread callback([&, raw] {
            entered = raw->enter();
            raw->leave();
        });
        while (!entered.load()) std::this_thread::yield();
        raw->disable();
        std::thread drainer([raw] { raw->drain(); });
        drainer.join();
        gate.reset(); // only safe once leave() released the gate
        callback.join();
    }
}
