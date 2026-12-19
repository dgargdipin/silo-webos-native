#include <doctest.h>

#ifdef SILO_HAVE_FFMPEG

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "media/player_session.hpp"
#include "player/media_io_worker.hpp"

#ifndef SILO_FIXTURE_DIR
#define SILO_FIXTURE_DIR "tests/fixtures"
#endif

using namespace std::chrono_literals;

namespace {

std::string fixture(const std::string& name) {
    for (const std::string& base : {std::string(SILO_FIXTURE_DIR), std::string("tests/fixtures"),
                                    std::string("/src/tests/fixtures")}) {
        const std::string candidate = base + "/" + name;
        if (std::filesystem::exists(candidate)) return candidate;
    }
    return {};
}

int64_t monoNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// Firmware double for the pipeline: accepts what it is given, publishes one
// frame per accepted video packet and settles the EOS request it reserved.
// Every report is evidence the controller can check, nothing is assumed.
struct FixtureAdapter final : player::PipelineAdapter {
    player::PipelineStats st;
    std::string firstVideoBytes;
    int loads = 0, unloads = 0, eosCalls = 0;
    uint64_t requests = 0;
    bool publishFrames = true;
    // Firmware orderings the device consult leaves open: PLAYING only after the
    // first accepted Feed, a decoder that refuses the head N times, and a
    // sample whose generation does not belong to the attempt's segment.
    bool observePlayingAfterFirstFeed = false;
    int refuseVideoFeeds = 0;
    // Model a current segment this attempt never set up: the sample that
    // establishes the attempt's generation is its own, every later sample
    // reports another one (as a flush of a segment this attempt does not own).
    bool reportStaleGeneration = false;
    mutable int samplesSinceLoad = 0;
    std::vector<std::pair<uint64_t, int64_t>> videoSubmissions; // (seq, pts)
    uint64_t firstAcceptedVideoSeq = 0;
    bool firstAcceptedSawObservation = false;

    bool load(const player::LoadSpec& spec, std::string& error) override {
        ++loads;
        if (spec.videoCodec.empty()) { error = "no video codec"; return false; }
        st.loaded = true;
        st.playAccepted = true;
        // Accepted Play admits media; PLAYING stays the separate observation.
        st.playing = true;
        st.playingObserved = !observePlayingAfterFirstFeed;
        st.generation = 1;
        samplesSinceLoad = 0;
        return true;
    }
    player::FeedResult feed(const player::Packet& p) override {
        if (p.kind == player::StreamKind::Video) {
            videoSubmissions.emplace_back(p.seq, p.ptsNs);
            if (refuseVideoFeeds > 0) {
                --refuseVideoFeeds;
                ++st.feedBufferFull;
                return player::FeedResult::BufferFull;
            }
            if (firstAcceptedVideoSeq == 0) {
                firstAcceptedVideoSeq = p.seq;
                firstAcceptedSawObservation = st.playingObserved;
            }
        }
        if (p.kind == player::StreamKind::Video && firstVideoBytes.empty() && p.data)
            firstVideoBytes = p.data->substr(0, 4);
        if (publishFrames && p.kind == player::StreamKind::Video && p.hasPts) {
            st.hasPresentationPts = true;
            st.presentationPtsNs = p.ptsNs;
            ++st.frameReady;
        }
        if (observePlayingAfterFirstFeed && p.kind == player::StreamKind::Video)
            st.playingObserved = true;
        return player::FeedResult::Ok;
    }
    bool unload(int, std::string& error) override {
        ++unloads;
        (void)error;
        st.loaded = false;
        return true;
    }
    bool flush() override {
        st.hasPresentationPts = false;
        st.presentationPtsNs = -1;
        ++st.generation;
        return true;
    }
    bool play() override { st.playingObserved = true; return true; }
    bool pause() override { return true; }
    bool pushEos() override {
        ++eosCalls;
        st.eosRequested = ++requests;
        st.eosCompleted = st.eosRequested;
        st.eosSettledRequest = st.eosRequested;
        st.eosSettledGeneration = st.generation;
        st.eosPending = 0;
        st.eosSettled = true;
        st.endOfStream += 1;
        return true;
    }
    void armSeek() override {}
    bool setHdrInfo(const std::string&) override { return true; }
    player::PipelineStats stats() const override {
        player::PipelineStats sample = st;
        if (reportStaleGeneration && ++samplesSinceLoad > 1)
            sample.generation = st.generation + 100;
        return sample;
    }
};

// Drives the frame loop with the real clock until `done` or the deadline. The
// producer is a real thread, so a test waits on evidence instead of guessing a
// number of ticks.
bool runUntil(media::PlayerSession& session, const std::function<bool()>& done,
              std::chrono::milliseconds timeout = 30000ms) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (;;) {
        if (done()) return true;
        if (std::chrono::steady_clock::now() >= deadline) return false;
        session.tick(monoNs());
        std::this_thread::sleep_for(1ms);
    }
}

media::PlaybackRequest request(const std::string& uri) {
    media::PlaybackRequest req;
    req.source.uri = uri;
    req.windowId = "wayland-window";
    return req;
}

} // namespace

TEST_CASE("m3 async session plays a fixture through the worker to settled EOS") {
    const std::string media = fixture("spike-clear.mkv");
    REQUIRE_FALSE(media.empty());
    player::MediaIoWorker worker;
    auto adapter = std::make_unique<FixtureAdapter>();
    FixtureAdapter* fake = adapter.get();
    media::PlayerSession session(worker, std::move(adapter));

    std::string error;
    REQUIRE(session.open(request(media), error));
    REQUIRE(runUntil(session, [&] {
        return session.snapshot().phase == media::SessionPhase::Terminal;
    }));
    // A natural end is only published from a settled EOS with an observed
    // frame, and the attempt really came through the worker.
    CHECK(session.snapshot().outcome == media::SessionOutcome::NaturalEnd);
    CHECK(session.snapshot().error.empty());
    CHECK(fake->eosCalls == 1);
    CHECK(session.snapshot().firstFrameSeen);
    CHECK(session.snapshot().fedVideo > 0);
    CHECK(session.snapshot().fedAudio > 0);
    CHECK(session.snapshot().stale == 0);
    CHECK(worker.stats().packetsPushed > 0);
    CHECK(worker.stats().packetsConverted > 0);
    // The worker converted AVCC to Annex-B; the session fed those bytes as-is.
    CHECK(fake->firstVideoBytes == std::string("\x00\x00\x00\x01", 4));

    // Teardown proves the worker reclaimed the attempt.
    REQUIRE(session.stop(error));
    CHECK(session.snapshot().cleanup == media::CleanupResult::Succeeded);
    CHECK(session.snapshot().outcome == media::SessionOutcome::NaturalEnd);
    CHECK(fake->unloads == 1);
}

TEST_CASE("m3 async session cancels a live worker and reports the acknowledged close") {
    const std::string media = fixture("spike-clear.mkv");
    REQUIRE_FALSE(media.empty());
    player::MediaIoWorker worker;
    auto adapter = std::make_unique<FixtureAdapter>();
    media::PlayerSession session(worker, std::move(adapter));

    std::string error;
    REQUIRE(session.open(request(media), error));
    // No frame loop ran: the producer may still be opening or already handing
    // off. Either way the attempt was never observed to reach an end.
    std::string cleanupError;
    REQUIRE(session.stop(cleanupError, media::SessionOutcome::Cancelled));
    CHECK(cleanupError.empty());
    CHECK(session.snapshot().cleanup == media::CleanupResult::Succeeded);
    CHECK(session.snapshot().outcome == media::SessionOutcome::Cancelled);
    CHECK(session.snapshot().state != media::SessionState::Failed);
}

TEST_CASE("m3 async session seeks through the worker and lands in the new segment") {
    // Keep enough video beyond the 2 s target to observe post-landing motion;
    // spike-clear ends at that target, so EOS can leave only a landing.
    const std::string media = fixture("spike-long-aac.mkv");
    REQUIRE_FALSE(media.empty());
    player::MediaIoWorker worker;
    auto adapter = std::make_unique<FixtureAdapter>();
    media::PlayerSession session(worker, std::move(adapter));

    std::string error;
    REQUIRE(session.open(request(media), error));
    REQUIRE(runUntil(session, [&] { return session.snapshot().firstFrameSeen; }));
    const uint64_t segment = session.snapshot().segment;

    REQUIRE(session.seekToNs(2000000000));
    CHECK(session.snapshot().phase == media::SessionPhase::Seeking);
    CHECK_FALSE(session.snapshot().hasObservedPosition);
    CHECK_FALSE(session.snapshot().positionVerified);
    REQUIRE(runUntil(session, [&] {
        return session.snapshot().phase == media::SessionPhase::Playing &&
               session.snapshot().hasLanding;
    }));
    // The landing came from a new segment, produced by the worker's own seek.
    CHECK(session.snapshot().segment > segment);
    CHECK(session.snapshot().landingTargetNs == 2000000000);
    // The observed sample is from the seek, not the beginning of the movie.
    CHECK(session.snapshot().landingNs > 500000000);
    const auto landing = session.snapshot();
    REQUIRE(landing.hasObservedPosition);
    CHECK(landing.observedPositionNs == landing.landingNs);
    CHECK_FALSE(landing.positionVerified);
    // The landing proves where the new segment arrived, not that it moved.
    // A later presentation from the same segment must qualify the clock.
    REQUIRE(runUntil(session, [&] { return session.snapshot().positionVerified; }));
    CHECK(session.snapshot().segment == landing.segment);
    CHECK(session.snapshot().positionNs > landing.landingNs);
    CHECK(session.snapshot().landingNs == landing.landingNs);
    std::string cleanupError;
    CHECK(session.stop(cleanupError));
}

TEST_CASE("m3 async session reports an unreadable resource as Failed, never as an end") {
    const std::filesystem::path path =
        std::filesystem::temp_directory_path() / "silo-async-session-not-media.bin";
    {
        std::ofstream out(path, std::ios::binary);
        out << "this is not a container";
    }
    player::MediaIoWorker worker;
    auto adapter = std::make_unique<FixtureAdapter>();
    FixtureAdapter* fake = adapter.get();
    media::PlayerSession session(worker, std::move(adapter));

    std::string error;
    REQUIRE(session.open(request(path.string()), error));
    REQUIRE(runUntil(session, [&] {
        return session.snapshot().phase == media::SessionPhase::Terminal;
    }));
    CHECK(session.snapshot().outcome == media::SessionOutcome::Failed);
    CHECK(session.snapshot().state == media::SessionState::Failed);
    CHECK(session.snapshot().error.find("media open failed") != std::string::npos);
    CHECK(fake->loads == 0); // no pipeline work for a source that never opened
    std::string cleanupError;
    CHECK(session.stop(cleanupError));
    std::filesystem::remove(path);
}

TEST_CASE("m3 async session starts when playing depends on feed") {
    const std::string media = fixture("spike-clear.mkv");
    REQUIRE_FALSE(media.empty());
    player::MediaIoWorker worker;
    auto adapter = std::make_unique<FixtureAdapter>();
    FixtureAdapter* fake = adapter.get();
    fake->observePlayingAfterFirstFeed = true; // PLAYING depends on accepted Feed
    media::PlayerSession session(worker, std::move(adapter));

    std::string error;
    REQUIRE(session.open(request(media), error));
    REQUIRE(runUntil(session, [&] {
        return session.snapshot().phase == media::SessionPhase::Playing;
    }));
    // The attempt prerolled while the transport was unobserved: the first
    // accepted Feed happened before any PLAYING callback, and it worked.
    CHECK_FALSE(fake->firstAcceptedSawObservation);
    CHECK(session.snapshot().fedVideo > 0);
    CHECK(session.snapshot().playingObserved);
    std::string cleanupError;
    CHECK(session.stop(cleanupError));
}

TEST_CASE("m3 async session starting_feed_retains_refused_head") {
    const std::string media = fixture("spike-clear.mkv");
    REQUIRE_FALSE(media.empty());
    player::MediaIoWorker worker;
    auto adapter = std::make_unique<FixtureAdapter>();
    FixtureAdapter* fake = adapter.get();
    fake->observePlayingAfterFirstFeed = true;
    fake->refuseVideoFeeds = 3; // the decoder refuses the head three times
    media::PlayerSession session(worker, std::move(adapter));

    std::string error;
    REQUIRE(session.open(request(media), error));
    REQUIRE(runUntil(session, [&] { return session.snapshot().fedVideo > 0; }));
    // A refused head is retried as the same packet: identity before and after
    // the refusals is sequence and timestamp, never a substitute packet.
    REQUIRE(fake->videoSubmissions.size() >= 4);
    CHECK(fake->videoSubmissions[0] == fake->videoSubmissions[1]);
    CHECK(fake->videoSubmissions[0] == fake->videoSubmissions[3]);
    CHECK(fake->firstAcceptedVideoSeq == fake->videoSubmissions[0].first);
    CHECK(session.snapshot().refused > 0);
    CHECK(session.snapshot().fedVideo > 0);
    // The head was retained and accepted before PLAYING was observed.
    CHECK(session.snapshot().phase == media::SessionPhase::Starting);
    REQUIRE(runUntil(session, [&] {
        return session.snapshot().phase == media::SessionPhase::Playing;
    }));
    std::string cleanupError;
    CHECK(session.stop(cleanupError));
}

TEST_CASE("m3 async session stale_generation_cannot_bootstrap_playback") {
    const std::string media = fixture("spike-clear.mkv");
    REQUIRE_FALSE(media.empty());
    player::MediaIoWorker worker;
    auto adapter = std::make_unique<FixtureAdapter>();
    FixtureAdapter* fake = adapter.get();
    fake->reportStaleGeneration = true; // the sample belongs to another segment
    media::PlayerSession session(worker, std::move(adapter));

    std::string error;
    REQUIRE(session.open(request(media), error));
    for (int i = 0; i < 200; ++i) {
        session.tick(monoNs());
        std::this_thread::sleep_for(1ms);
    }
    // Readiness from a segment this attempt does not own starts nothing.
    CHECK(session.snapshot().phase != media::SessionPhase::Playing);
    CHECK(session.snapshot().fedVideo == 0);
    CHECK(session.snapshot().fedAudio == 0);
    CHECK(fake->videoSubmissions.empty());
    std::string cleanupError;
    CHECK(session.stop(cleanupError));
}

TEST_CASE("a qualified current landing is a display clock but never a checkpoint") {
    media::SessionSnapshot value;
    value.phase = media::SessionPhase::Seeking;
    value.hasObservedPosition = true;
    value.observedPositionNs = 9'000'000'000LL; // arbitrary preroll is not a clock
    CHECK_FALSE(value.displayPosition().has_value());
    value.phase = media::SessionPhase::Playing;
    CHECK_FALSE(value.displayPosition().has_value());
    value.hasLanding = true;
    value.firstFrameSeen = true;
    value.landingNs = 3'000'000'000LL;
    CHECK(value.displayPosition() == std::optional<std::int64_t>{value.landingNs});
    CHECK_FALSE(value.positionVerified);
    value.phase = media::SessionPhase::Paused;
    CHECK(value.displayPosition() == std::optional<std::int64_t>{value.landingNs});
    value.phase = media::SessionPhase::Playing;
    value.positionNs = 3'100'000'000LL;
    value.hasPosition = value.positionVerified = true;
    CHECK(value.displayPosition() == std::optional<std::int64_t>{value.positionNs});
    value.phase = media::SessionPhase::Switching;
    CHECK_FALSE(value.displayPosition().has_value());
}

#endif // SILO_HAVE_FFMPEG
