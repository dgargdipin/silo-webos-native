#include <doctest.h>

#include <memory>
#include <nlohmann/json.hpp>
#include <string>

#include "../support/scripted_media_io.hpp"
#include "../support/scripted_pipeline.hpp"
#include "../support/virtual_clock.hpp"
#include "media/player_session.hpp"
#include "platform/playback_evidence.hpp"

namespace {

using nlohmann::json;

json parseEvidence(const std::string& text) {
    const json parsed = json::parse(text, nullptr, false);
    REQUIRE_FALSE(parsed.is_discarded());
    return parsed;
}

player::StreamInfo videoStream() {
    player::StreamInfo s;
    s.index = 0;
    s.kind = player::StreamKind::Video;
    s.codecName = "h264";
    s.width = 320;
    s.height = 180;
    s.fpsRate = 15;
    s.fpsScale = 1;
    return s;
}

player::StreamInfo audioStream() {
    player::StreamInfo s;
    s.index = 1;
    s.kind = player::StreamKind::Audio;
    s.codecName = "aac";
    s.channels = 2;
    s.sampleRate = 48000;
    return s;
}

std::shared_ptr<player::OpenedMedia> inventory() {
    auto opened = std::make_shared<player::OpenedMedia>();
    opened->streams = {videoStream(), audioStream()};
    opened->durationNs = 60000000000LL;
    return opened;
}

media::PlaybackRequest request() {
    media::PlaybackRequest req;
    // HTTP is the production network route and needs no fixture on disk.
    req.source.uri = "http://127.0.0.1:9/qa-fixture.mkv";
    req.windowId = "wayland-window";
    return req;
}

// One real session over the scripted producer/firmware doubles, so a terminal
// record is observed through the same publication path production uses.
struct ScriptedAttempt {
    testsupport::VirtualClock clock;
    testsupport::ScriptedMediaIo io;
    testsupport::ScriptedPipeline* firmware = nullptr;
    std::unique_ptr<media::PlayerSession> session;
    int64_t nowNs = 0;

    ScriptedAttempt(testsupport::ScriptedPipelineBehavior behavior, uint64_t attemptId) {
        io.inventory = inventory();
        auto pipeline = std::make_unique<testsupport::ScriptedPipeline>(clock, behavior);
        firmware = pipeline.get();
        media::SessionConfig cfg;
        cfg.attemptId = attemptId;
        session = std::make_unique<media::PlayerSession>(io, std::move(pipeline), cfg);
    }

    bool open() {
        std::string error;
        return session->open(request(), error);
    }

    const media::SessionSnapshot& snapshot() const { return session->snapshot(); }

    // Steps the frame loop until `done` or the tick budget is spent.
    template <typename Pred>
    int tickUntil(Pred done, int maxTicks = 20000) {
        int ticks = 0;
        while (ticks < maxTicks && !done()) {
            session->tick(nowNs);
            nowNs += 1000000;
            ++ticks;
        }
        return ticks;
    }
};

} // namespace

TEST_CASE("m3 evidence publishes schema v1 with null unknowns") {
    // Nothing was observed: every unobservable fact must be null, not 0/false
    // that would read as an observation.
    const media::SessionSnapshot session;
    const player::RoutePlan route;
    const player::PipelineStats stats;
    const platform::EvidenceDiagnostics diagnostics;
    const std::string text =
        platform::playbackEvidenceJson(session, route, stats, diagnostics);
    const json j = parseEvidence(text);

    CHECK(j["schemaVersion"] == 1);
    for (const char* group :
         {"run", "session", "clock", "video", "audio", "pipeline", "io", "timing"})
        CHECK(j.contains(group));
    CHECK(j["io"].is_null()); // a local source has no HTTP transport evidence

    CHECK(j["session"]["phase"] == "idle");
    CHECK(j["session"]["outcome"].is_null());
    CHECK(j["session"]["cleanup"] == "notRequired");
    CHECK(j["session"]["positionNs"].is_null());
    CHECK(j["session"]["observedPositionNs"].is_null());
    CHECK(j["session"]["observedPositionSegment"].is_null());
    CHECK(j["session"]["landingNs"].is_null());
    CHECK(j["session"]["durationNs"].is_null());
    CHECK(j["session"]["terminalReason"].is_null());
    // No adapter sample: an unloaded attempt is not a measured "not loaded".
    CHECK(j["session"]["loaded"].is_null());
    CHECK(j["session"]["loadCompleted"].is_null());
    CHECK(j["session"]["playAccepted"].is_null());
    CHECK(j["session"]["unloadCompleted"].is_null());
    CHECK(j["session"]["generation"].is_null());
    CHECK(j["session"]["eosProven"].is_null());
    // Nothing resumed yet: no baseline and no pending resume is a fact.
    CHECK(j["session"]["resumeCallbackBase"].is_null());
    CHECK(j["session"]["resumePending"].is_null());
    // No probe inventory: the audio decision is still undecided.
    CHECK(j["session"]["disposition"].is_null());

    CHECK(j["run"]["id"].is_null());
    CHECK(j["run"]["binarySha256"].is_null());
    CHECK(j["run"]["binarySha256Match"].is_null());
    CHECK(j["run"]["firmware"].is_null());
    CHECK(j["run"]["elapsedMs"].is_null());

    CHECK(j["clock"]["presentationPtsNs"].is_null());
    CHECK(j["clock"]["maxCallbackGapMs"].is_null());
    CHECK(j["clock"]["frameReadyCount"].is_null());
    CHECK(j["clock"]["playbackRate"].is_null());

    CHECK(j["video"]["streamIndex"].is_null());
    CHECK(j["video"]["sourceCodec"].is_null());
    CHECK(j["video"]["width"].is_null());
    CHECK(j["video"]["hdrType"].is_null());
    // No route, no adapter sample: every HDR observation is unavailable.
    for (const char* observation : {"sourceMetadata", "encodedMetadataRetained",
                                    "declarationSubmitted", "declarationAccepted",
                                    "decodingObserved", "outputModeConfirmed"})
        CHECK(j["video"]["hdr"][observation].is_null());
    CHECK(j["video"]["exportedReady"].is_null());
    CHECK(j["video"]["fedPackets"].is_null());
    CHECK(j["video"]["feedFullCount"].is_null());
    // No DV configuration on the route: EL/RPU are unknown, not false.
    CHECK(j["video"]["elPresent"].is_null());
    CHECK(j["video"]["rpuPresent"].is_null());

    CHECK(j["audio"]["streamIndex"].is_null());
    CHECK(j["audio"]["sourceCodec"].is_null());
    CHECK(j["audio"]["sampleRateHz"].is_null());
    CHECK(j["audio"]["presentedPtsNs"].is_null());
    CHECK(j["audio"]["route"] == "none");
    // Receiver passthrough and accepted-track evidence are never inferred.
    CHECK(j["audio"]["passthrough"].is_null());
    CHECK(j["audio"]["acceptedStreamIndex"].is_null());

    CHECK(j["pipeline"]["firstError"].is_null());
    CHECK(j["pipeline"]["lastError"].is_null());
    CHECK(j["pipeline"]["playingCallbacks"].is_null());
    CHECK(j["pipeline"]["bufferFullCount"].is_null());
    CHECK(j["pipeline"]["feedBufferFullCount"].is_null());
    CHECK(j["pipeline"]["recentEvents"].empty());

    for (const char* timing : {"loopMs", "renderMs", "swapMs", "demuxMs", "feedMs"})
        CHECK(j["timing"][timing].is_null());

    // No delivery URI (or a credential in one) can reach /state from here.
    CHECK(text.find("http") == std::string::npos);
}

TEST_CASE("m3 evidence publishes the attempt's transport throughput") {
    media::SessionSnapshot session;
    player::RangeAvio::Stats transport;
    transport.bytesRead = 6 * 1024 * 1024;
    transport.bytesTransferred = 8 * 1024 * 1024;
    transport.windows = 4;
    transport.prefetchedWindows = 3;
    transport.waitNs = 2000000;  // 2 ms
    transport.copyNs = 3000000;  // 3 ms
    transport.averageBytesPerSecond = 42.5 * 1024 * 1024;
    transport.rollingWindows = 4;
    transport.windowBytes = 2 * 1024 * 1024;
    session.io = transport;

    const json j = parseEvidence(platform::playbackEvidenceJson(
        session, player::RoutePlan{}, player::PipelineStats{},
        platform::EvidenceDiagnostics{}));
    REQUIRE_FALSE(j["io"].is_null());
    CHECK(j["io"]["bytesRead"] == 6 * 1024 * 1024);
    CHECK(j["io"]["windows"] == 4);
    CHECK(j["io"]["prefetchedWindows"] == 3);
    CHECK(j["io"]["waitMs"] == doctest::Approx(2.0));
    CHECK(j["io"]["copyMs"] == doctest::Approx(3.0));
    CHECK(j["io"]["averageBytesPerSecond"] == doctest::Approx(42.5 * 1024 * 1024));
    CHECK(j["io"]["windowBytes"] == 2 * 1024 * 1024);

    // No transfer landed yet: the average is unknown, never a measured-looking 0.
    session.io = player::RangeAvio::Stats{};
    const json empty = parseEvidence(platform::playbackEvidenceJson(
        session, player::RoutePlan{}, player::PipelineStats{},
        platform::EvidenceDiagnostics{}));
    CHECK(empty["io"]["averageBytesPerSecond"].is_null());
    CHECK(empty["io"]["windows"] == 0);
}

TEST_CASE("m3 evidence publishes adaptive transport mode and safe parallel diagnostics") {
    media::SessionSnapshot session;
    player::RangeAvio::Stats transport;
    transport.transportMode = "auto";
    transport.lane2State = "parallel";
    transport.parallelReadActive = true;
    transport.parallelReadLabel = "Parallel read active";
    transport.observedBytesPerSecond = 12.5 * 1024 * 1024;
    transport.singleLaneSampleBytesPerSecond = 8.0 * 1024 * 1024;
    transport.dualLaneSampleBytesPerSecond = 12.5 * 1024 * 1024;
    transport.singleLaneSamples = 2;
    transport.dualLaneSamples = 2;
    transport.cleanSequentialWindows = 3;
    transport.lane2Opens = 1;
    transport.lane2Keeps = 1;
    transport.lane2Locks = 0;
    transport.lane2Parks = 0;
    transport.lastSampleResult = "kept";
    transport.cacheUsedBytes = 8 * 1024 * 1024;
    transport.cacheCeilingBytes = 120LL * 1024 * 1024;
    transport.contiguousValidatedBytes = 16 * 1024 * 1024;
    session.io = transport;
    platform::EvidenceDiagnostics diag;
    diag.transportMode = "auto";
    const json j = parseEvidence(platform::playbackEvidenceJson(
        session, player::RoutePlan{}, player::PipelineStats{}, diag));
    CHECK(j["run"]["transportMode"] == "auto");
    CHECK(j["io"]["transportMode"] == "auto");
    CHECK(j["io"]["lane2State"] == "parallel");
    CHECK(j["io"]["parallelReadActive"] == true);
    CHECK(j["io"]["parallelReadLabel"] == "Parallel read active");
    CHECK(j["io"]["observedBytesPerSecond"] == doctest::Approx(12.5 * 1024 * 1024));
    CHECK(j["io"]["lane2"]["opens"] == 1);
    CHECK(j["io"]["lane2"]["keeps"] == 1);
    CHECK(j["io"]["lane2"]["samples"]["single"] == 2);
    CHECK(j["io"]["lane2"]["samples"]["dual"] == 2);
    CHECK(j["io"]["cacheCeilingBytes"] == 120LL * 1024 * 1024);
    const std::string text = j.dump();
    for (const char* forbidden : {"2x faster", "2x", "100% of bandwidth", "guaranteed",
                                  "smooth playback"})
        CHECK(text.find(forbidden) == std::string::npos);
    diag.transportMode = "single";
    transport.parallelReadActive = false;
    transport.parallelReadLabel.clear();
    transport.lane2State = "single";
    transport.transportMode = "single";
    session.io = transport;
    const json s = parseEvidence(platform::playbackEvidenceJson(
        session, player::RoutePlan{}, player::PipelineStats{}, diag));
    CHECK(s["run"]["transportMode"] == "single");
    CHECK(s["io"]["parallelReadLabel"].is_null());
    CHECK(s["io"]["parallelReadActive"] == false);
}

TEST_CASE("m3 evidence keeps a retained terminal record after cleanup") {
    media::SessionSnapshot session;
    session.phase = media::SessionPhase::Terminal;
    session.outcome = media::SessionOutcome::Failed;
    session.cleanup = media::CleanupResult::Succeeded;
    session.attempt = 3;
    session.segment = 7;
    session.dispositionKnown = true;
    session.disposition = player::RouteDisposition::Playable;
    session.error = "pipeline error: decoder error";
    session.hasPosition = true;
    session.positionVerified = true;
    session.positionNs = 9000000000LL;
    session.hasObservedPosition = true;
    session.observedPositionNs = 9000000000LL;
    session.firstFrameSeen = true;

    player::RoutePlan route;
    route.videoStreamIndex = 0;
    route.videoSourceCodec = "hevc";
    route.videoCodec = "H265";
    route.videoProfile = 2;
    route.width = 3840;
    route.height = 2160;
    route.hdr.colorTransfer = 16; // the source declared HDR10
    route.audio.streamIndex = 1;
    route.audio.sourceCodec = "eac3";
    route.audio.wireCodec = "AC3 PLUS";

    player::PipelineStats stats;
    stats.loads = 1;
    stats.generation = 7;
    stats.frameReady = 12;
    stats.hdrState = player::HdrSignalling::Accepted;
    stats.hasPresentationPts = true;
    stats.presentationPtsNs = 9000000000LL;
    stats.errors = 1;
    stats.firstError = "decoder error";
    stats.lastError = "decoder error";
    stats.eosRequested = 4;
    stats.eosCompleted = 4;
    stats.eosSettled = true;
    stats.eosSettledRequest = 4;
    stats.eosSettledGeneration = 7;
    stats.unloadCompleted = 1;

    platform::PlaybackEvidence evidence;
    evidence.observe(session, route, stats);
    CHECK(evidence.retained());

    // Teardown replaces the live snapshot with an idle one; the terminal
    // record must survive so a poll after the end still explains the run.
    evidence.observe(media::SessionSnapshot{}, player::RoutePlan{}, player::PipelineStats{});
    CHECK(evidence.retained());

    platform::EvidenceDiagnostics diagnostics;
    diagnostics.run.runId = "run-42";
    diagnostics.mode = "spike";
    diagnostics.elapsedMs = 31000;
    diagnostics.snapshotSeq = 9;
    const json j = parseEvidence(evidence.json(diagnostics));

    CHECK(j["run"]["id"] == "run-42");
    CHECK(j["run"]["mode"] == "spike");
    CHECK(j["run"]["elapsedMs"] == 31000);
    CHECK(j["run"]["snapshotSeq"] == 9);

    CHECK(j["session"]["phase"] == "terminal");
    CHECK(j["session"]["outcome"] == "failed");
    CHECK(j["session"]["cleanup"] == "succeeded");
    CHECK(j["session"]["attempt"] == 3);
    CHECK(j["session"]["generation"] == 7);
    CHECK(j["session"]["segment"] == 7);
    CHECK(j["session"]["disposition"] == "playable");
    CHECK(j["session"]["eosRequested"] == 4);
    CHECK(j["session"]["eosSettledRequest"] == 4);
    CHECK(j["session"]["eosSettledGeneration"] == 7);
    CHECK(j["session"]["eosProven"]);
    CHECK(j["session"]["error"] == "pipeline error: decoder error");
    CHECK(j["session"]["positionNs"] == 9000000000LL);
    CHECK(j["session"]["observedPositionSegment"] == 7);
    CHECK(j["clock"]["presentationPtsNs"] == 9000000000LL);
    CHECK(j["pipeline"]["firstError"] == "decoder error");
    CHECK(j["pipeline"]["errors"] == 1);

    // Route facts and the four evidence levels survive the teardown too.
    CHECK(j["video"]["sourceCodec"] == "hevc");
    CHECK(j["video"]["width"] == 3840);
    CHECK(j["video"]["profile"] == 2);
    // Six independent HDR observations survive the teardown too: what the
    // source declared, what was submitted and accepted, and that frames were
    // decoded. The encoded stream and the panel mode were never observed.
    CHECK(j["video"]["hdr"]["sourceMetadata"]);
    CHECK(j["video"]["hdr"]["declarationSubmitted"]);
    CHECK(j["video"]["hdr"]["declarationAccepted"]);
    CHECK(j["video"]["hdr"]["decodingObserved"]);
    CHECK(j["video"]["hdr"]["encodedMetadataRetained"].is_null());
    CHECK(j["video"]["hdr"]["outputModeConfirmed"].is_null()); // never inferred
    CHECK(j["audio"]["sourceCodec"] == "eac3");
    CHECK(j["audio"]["wireCodec"] == "AC3 PLUS");
    CHECK(j["audio"]["route"] == "nativeElementary");
    CHECK(j["audio"]["passthrough"].is_null());

    // A later attempt replaces the retained record; the default snapshot above
    // did not.
    media::SessionSnapshot next;
    next.attempt = 4;
    next.phase = media::SessionPhase::Playing;
    evidence.observe(next, route, stats);
    CHECK_FALSE(evidence.retained());
    const json replaced = parseEvidence(evidence.json(diagnostics));
    CHECK(replaced["session"]["attempt"] == 4);
    CHECK(replaced["session"]["phase"] == "playing");
    CHECK(replaced["session"]["outcome"].is_null());
}

TEST_CASE("m3 the six HDR observations are independent and unknowns stay null") {
    player::RoutePlan route;
    route.videoStreamIndex = 0;
    route.hdr.colorTransfer = 18; // HLG: the source declared it
    route.hdr.colorPrimaries = 9;
    player::PipelineStats stats;
    stats.loads = 1;
    stats.hdrState = player::HdrSignalling::Pending; // stored, no verdict yet
    platform::EvidenceDiagnostics diagnostics;
    const auto hdr = [&](const media::SessionSnapshot& session, const player::RoutePlan& r,
                         const player::PipelineStats& s) {
        const json j = parseEvidence(playbackEvidenceJson(session, r, s, diagnostics));
        return j["video"]["hdr"];
    };
    const media::SessionSnapshot session;

    // Declared and submitted, not yet answered, nothing decoded yet.
    json h = hdr(session, route, stats);
    CHECK(h["sourceMetadata"] == true);
    CHECK(h["declarationSubmitted"] == true);
    CHECK(h["declarationAccepted"].is_null()); // pending is not a refusal
    CHECK(h["decodingObserved"] == false);
    CHECK(h["encodedMetadataRetained"].is_null());
    CHECK(h["outputModeConfirmed"].is_null());

    // The firmware's verdict is its own observation: frames arriving decode
    // nothing about the declaration, and a stale snapshot flag is not evidence.
    media::SessionSnapshot stale;
    stale.hdr.declarationAccepted = true;
    stale.hdr.sourceMetadata = true;
    h = hdr(stale, route, stats);
    CHECK(h["declarationAccepted"].is_null());
    stats.frameReady = 5;
    h = hdr(stale, route, stats);
    CHECK(h["decodingObserved"] == true);
    CHECK(h["declarationAccepted"].is_null());

    stats.hdrState = player::HdrSignalling::Failed;
    h = hdr(stale, route, stats);
    CHECK(h["declarationAccepted"] == false);
    CHECK(h["declarationSubmitted"] == true);
    stats.hdrState = player::HdrSignalling::Accepted;
    CHECK(hdr(stale, route, stats)["declarationAccepted"] == true);

    // A route that declared nothing in the source: no metadata, nothing
    // submitted, nothing to accept. Frames still prove decoding.
    player::RoutePlan plain;
    plain.videoStreamIndex = 0;
    stats.hdrState = player::HdrSignalling::NotRequested;
    h = hdr(stale, plain, stats);
    CHECK(h["sourceMetadata"] == false);
    CHECK(h["declarationSubmitted"] == false);
    CHECK(h["declarationAccepted"].is_null());
    CHECK(h["decodingObserved"] == true);

    // The one observation the player cannot make itself: the panel/receiver
    // mode is reported only by something that saw it.
    media::SessionSnapshot observedMode;
    observedMode.hdr.outputModeConfirmed = true;
    CHECK(hdr(observedMode, plain, stats)["outputModeConfirmed"] == true);
}

TEST_CASE("m3 evidence tracks a pending cleanup until it resolves") {
    media::SessionSnapshot session;
    session.phase = media::SessionPhase::Terminal;
    session.outcome = media::SessionOutcome::NaturalEnd;
    session.cleanup = media::CleanupResult::Pending;
    session.attempt = 1;
    platform::PlaybackEvidence evidence;
    evidence.observe(session, player::RoutePlan{}, player::PipelineStats{});
    CHECK_FALSE(evidence.retained()); // still owed: keep observing

    player::PipelineStats stats;
    stats.loads = 1;
    stats.unloadCompleted = 1;
    session.cleanup = media::CleanupResult::Succeeded;
    evidence.observe(session, player::RoutePlan{}, stats);
    CHECK(evidence.retained());
    const json j = parseEvidence(evidence.json(platform::EvidenceDiagnostics{}));
    CHECK(j["session"]["outcome"] == "naturalEnd");
    CHECK(j["session"]["cleanup"] == "succeeded");
    CHECK(j["session"]["unloadCompleted"] == 1);
}

TEST_CASE("m3 a failed unload publishes outcome, cleanup and the final adapter sample") {
    testsupport::ScriptedPipelineBehavior behavior;
    behavior.inlineLoadCompleted = 1;
    behavior.unloadOk = false; // the firmware refuses the Unload
    ScriptedAttempt attempt(behavior, 4);
    REQUIRE(attempt.open());
    REQUIRE(attempt.snapshot().phase == media::SessionPhase::Opening);
    attempt.tickUntil([&] { return attempt.snapshot().phase == media::SessionPhase::Starting; });
    REQUIRE(attempt.snapshot().phase == media::SessionPhase::Starting);
    CHECK(attempt.firmware->stats().loads == 1);

    std::string stopError;
    CHECK_FALSE(attempt.session->stop(stopError));
    REQUIRE_FALSE(stopError.empty());

    // The final facts are read from the still-owned attempt: the resolved
    // cleanup from the snapshot, the counters from the adapter.
    const media::SessionSnapshot terminal = attempt.snapshot();
    const player::PipelineStats finalStats = attempt.session->pipelineStats();
    CHECK(terminal.phase == media::SessionPhase::Terminal);
    CHECK(terminal.cleanup == media::CleanupResult::Failed);
    CHECK(terminal.outcome == media::SessionOutcome::UserStop);
    CHECK(finalStats.loads == 1);
    CHECK(finalStats.unloadCompleted == 0); // measured zero, not an unavailable sample

    platform::PlaybackEvidence evidence;
    evidence.observe(terminal, attempt.session->route(), finalStats);
    CHECK(evidence.retained());
    const json j = parseEvidence(evidence.json(platform::EvidenceDiagnostics{}));
    CHECK(j["session"]["attempt"] == 4);
    CHECK(j["session"]["phase"] == "terminal");
    CHECK(j["session"]["outcome"] == "userStop");
    CHECK(j["session"]["cleanup"] == "failed");
    CHECK(j["session"]["cleanupError"] == stopError);
    CHECK(j["session"]["loadCompleted"] == 1);
    CHECK(j["session"]["loaded"] == true); // the refused Unload left it loaded
    CHECK(j["session"]["unloadCompleted"] == 0);
    CHECK(j["pipeline"]["firstError"] == "scripted Unload refused");
    CHECK(j["pipeline"]["errors"] == 0);
}

TEST_CASE("m3 natural end retains evidence through teardown") {
    testsupport::ScriptedPipelineBehavior behavior;
    behavior.inlineLoadCompleted = 1;
    behavior.playingBeforePlayReturns = true;
    behavior.inlineEndOfStreams = 1; // the firmware settles the EOS inline
    behavior.framePerAcceptedVideo = true;
    ScriptedAttempt attempt(behavior, 5);
    REQUIRE(attempt.open());
    attempt.io.pushVideo(0, 0);
    attempt.io.pushAudio(1, 0);
    attempt.io.publishEndOfInput(attempt.io.lastSequence());
    attempt.tickUntil(
        [&] { return attempt.snapshot().phase == media::SessionPhase::Terminal; });
    REQUIRE(attempt.snapshot().phase == media::SessionPhase::Terminal);
    CHECK(attempt.snapshot().outcome == media::SessionOutcome::NaturalEnd);

    std::string stopError;
    CHECK(attempt.session->stop(stopError));
    const media::SessionSnapshot terminal = attempt.snapshot();
    const player::PipelineStats finalStats = attempt.session->pipelineStats();
    CHECK(terminal.cleanup == media::CleanupResult::Succeeded);
    CHECK(finalStats.unloadCompleted == 1);

    platform::PlaybackEvidence evidence;
    evidence.observe(terminal, attempt.session->route(), finalStats);
    // The idle snapshot every later frame would publish must not erase it.
    evidence.observe(media::SessionSnapshot{}, player::RoutePlan{}, player::PipelineStats{});
    CHECK(evidence.retained());
    const json j = parseEvidence(evidence.json(platform::EvidenceDiagnostics{}));
    CHECK(j["session"]["outcome"] == "naturalEnd");
    CHECK(j["session"]["cleanup"] == "succeeded");
    CHECK(j["session"]["unloadCompleted"] == 1);
    CHECK(j["session"]["loadCompleted"] == 1);
    CHECK(j["session"]["loaded"] == false); // current state after the Unload
    CHECK(j["session"]["eosProven"] == true);
}

TEST_CASE("m3 a refused open publishes terminal evidence instead of fabricated counters") {
    // An unsupported route never reaches the adapter: the attempt is terminal
    // and every adapter fact is unknown, not a zero that reads as observation.
    ScriptedAttempt attempt({}, 6);
    media::PlaybackRequest req;
    req.source.uri = "smb://nas/clip.mkv"; // unsupported scheme
    std::string error;
    CHECK_FALSE(attempt.session->open(req, error));
    CHECK_FALSE(error.empty());
    std::string stopError;
    CHECK(attempt.session->stop(stopError));

    const media::SessionSnapshot terminal = attempt.snapshot();
    const player::PipelineStats finalStats = attempt.session->pipelineStats();
    CHECK(terminal.phase == media::SessionPhase::Terminal);
    CHECK(terminal.outcome == media::SessionOutcome::Failed);
    CHECK(terminal.cleanup == media::CleanupResult::Succeeded); // nothing was owed
    CHECK(finalStats.loads == 0);

    platform::PlaybackEvidence evidence;
    evidence.observe(terminal, attempt.session->route(), finalStats);
    CHECK(evidence.retained());
    const json j = parseEvidence(evidence.json(platform::EvidenceDiagnostics{}));
    CHECK(j["session"]["attempt"] == 6);
    CHECK(j["session"]["outcome"] == "failed");
    CHECK(j["session"]["cleanup"] == "succeeded");
    CHECK(j["session"]["disposition"].is_null()); // no inventory: undecided
    CHECK(j["session"]["loaded"].is_null());
    CHECK(j["session"]["playAccepted"].is_null());
    CHECK(j["session"]["unloadCompleted"].is_null());
    CHECK(j["video"]["fedPackets"].is_null());
    CHECK(j["pipeline"]["errors"].is_null());
}

TEST_CASE("m3 a second attempt gets a new id and stale evidence cannot answer for it") {
    testsupport::ScriptedPipelineBehavior behavior;
    behavior.inlineLoadCompleted = 1;
    ScriptedAttempt first(behavior, 10);
    REQUIRE(first.open());
    first.tickUntil([&] { return first.snapshot().phase == media::SessionPhase::Starting; });
    std::string stopError;
    CHECK(first.session->stop(stopError));

    platform::PlaybackEvidence evidence;
    evidence.observe(first.snapshot(), first.session->route(), first.session->pipelineStats());
    CHECK(evidence.retained());
    CHECK(evidence.snapshot().attempt == 10);

    // The application allocates the next attempt: a fresh session cannot reuse
    // a frozen id, and the old record stays answerable until it does.
    ScriptedAttempt second(behavior, 11);
    REQUIRE(second.open());
    second.tickUntil([&] { return second.snapshot().phase == media::SessionPhase::Starting; });
    // Re-observing the previous attempt (e.g. a late poll) must not replace it.
    evidence.observe(first.snapshot(), first.session->route(), first.session->pipelineStats());
    CHECK(evidence.snapshot().attempt == 10);
    evidence.observe(second.snapshot(), second.session->route(), second.session->pipelineStats());
    CHECK_FALSE(evidence.retained());
    CHECK(evidence.snapshot().attempt == 11);
    CHECK(parseEvidence(evidence.json(platform::EvidenceDiagnostics{}))["session"]["attempt"] ==
          11);

    // A session that was not given an application id takes a process-wide id,
    // so an unkeyed caller can never collide with the allocated sequence (and
    // never restarts at 1 after a previous attempt was frozen).
    ScriptedAttempt unnumbered({}, 0);
    REQUIRE(unnumbered.open());
    const uint64_t firstAuto = unnumbered.snapshot().attempt;
    CHECK(firstAuto >= 1); // a real id, never the 0 sentinel
    CHECK(firstAuto != 10);
    CHECK(firstAuto != 11);
    ScriptedAttempt unnumbered2({}, 0);
    REQUIRE(unnumbered2.open());
    CHECK(unnumbered2.snapshot().attempt > firstAuto); // monotonic, never restarting
}

TEST_CASE("m3 evidence redacts credential-bearing error and event text") {
    media::SessionSnapshot session;
    session.phase = media::SessionPhase::Terminal;
    session.outcome = media::SessionOutcome::Failed;
    session.cleanup = media::CleanupResult::Failed;
    session.attempt = 2;
    session.error = "open failed for http://user:secret@host.invalid/v.mkv?token=abcdef";
    session.cleanupError = "close refused by https://host.invalid:8443/close?sig=deadbeef";

    player::PipelineStats stats;
    stats.loads = 1;
    stats.errors = 1;
    stats.firstError = "feed failed: http://host.invalid/a.mkv?X-Amz-Signature=feedsecret";
    stats.lastError = stats.firstError;
    player::PipelineEvent event;
    event.seq = 12;
    event.type = "strError";
    event.text = "callback for http://host.invalid/b.mkv?X-Amz-Credential=eventsecret";
    stats.recentEventRecords.push_back(event);

    const json j =
        parseEvidence(platform::playbackEvidenceJson(session, player::RoutePlan{}, stats, {}));
    const std::string text = j.dump();

    for (const char* secret : {"secret", "abcdef", "deadbeef", "feedsecret", "eventsecret"})
        CHECK(text.find(secret) == std::string::npos);
    // The raw event id and the mapped type survive redaction.
    CHECK(j["pipeline"]["recentEvents"][0]["seq"] == 12);
    CHECK(j["pipeline"]["recentEvents"][0]["type"] == "strError");
    CHECK(j["session"]["cleanupError"].get<std::string>().find("sig=***") != std::string::npos);
    CHECK(j["session"]["error"].get<std::string>().find("host.invalid/v.mkv") !=
          std::string::npos);
}

TEST_CASE("m3 evidence exports playing callbacks and the resume baseline") {
    // The device probe reads exactly these three to prove a transport resume
    // was observed: the adapter's callback counter, the count the resume
    // baselined, and whether that resumed transport is still unobserved.
    const media::SessionSnapshot session;
    const player::RoutePlan route;
    player::PipelineStats stats;
    stats.loads = 1; // an adapter sample exists: the counters are measured
    stats.playingCallbacks = 3;
    platform::EvidenceDiagnostics diagnostics;
    diagnostics.resumeCallbackBase = 2;
    diagnostics.resumePending = true;
    const json j =
        parseEvidence(platform::playbackEvidenceJson(session, route, stats, diagnostics));
    CHECK(j["pipeline"]["playingCallbacks"] == 3);
    CHECK(j["session"]["resumeCallbackBase"] == 2);
    CHECK(j["session"]["resumePending"] == true);

    // The resume observed a later PLAYING callback: pending resolves to false,
    // the baseline stays the one that was taken.
    diagnostics.resumePending = false;
    const json resolved =
        parseEvidence(platform::playbackEvidenceJson(session, route, stats, diagnostics));
    CHECK(resolved["session"]["resumeCallbackBase"] == 2);
    CHECK(resolved["session"]["resumePending"] == false);
}

TEST_CASE("m3 evidence publishes the live playback notice and null when none") {
    const media::SessionSnapshot session;
    const player::RoutePlan route;
    const player::PipelineStats stats;

    platform::EvidenceDiagnostics diagnostics;
    const json none = parseEvidence(
        platform::playbackEvidenceJson(session, route, stats, diagnostics));
    CHECK(none.contains("notice"));
    CHECK(none["notice"].is_null());

    platform::NoticeEvidence notice;
    notice.kind = "refusal";
    notice.reasonCode = "unsupported_audio";
    notice.operationId = "audio.select";
    notice.attempt = 7;
    notice.ageMs = 250;
    notice.recoveryActions = {"Retry", "Versions", "Back"};
    diagnostics.notice = notice;
    const json shown =
        parseEvidence(platform::playbackEvidenceJson(session, route, stats, diagnostics));
    CHECK(shown["notice"]["kind"] == "refusal");
    CHECK(shown["notice"]["reasonCode"] == "unsupported_audio");
    CHECK(shown["notice"]["operationId"] == "audio.select");
    CHECK(shown["notice"]["attempt"] == 7);
    CHECK(shown["notice"]["ageMs"] == 250);
    CHECK(shown["notice"]["recoveryActions"] ==
          json::array({"Retry", "Versions", "Back"}));

    // Attaching a live notice to an already serialized player object replaces
    // its field without touching the attempt's other facts.
    const std::string base = R"({"session":{"attempt":7}})";
    const json attached = parseEvidence(platform::playbackEvidenceWithNotice(base, notice));
    CHECK(attached["session"]["attempt"] == 7);
    CHECK(attached["notice"]["reasonCode"] == "unsupported_audio");
    const json cleared = parseEvidence(platform::playbackEvidenceWithNotice(base, std::nullopt));
    CHECK(cleared["notice"].is_null());
    CHECK(cleared["session"]["attempt"] == 7);
}

TEST_CASE("evidence publishes the typed refill terminal reason and null otherwise") {
    media::SessionSnapshot session;
    session.phase = media::SessionPhase::Terminal;
    session.outcome = media::SessionOutcome::Failed;
    session.terminalReason = player::TerminalReason::RefillTimeout;
    session.error = "buffering timed out: video cushion was not refilled within 20000 ms";
    const json refill = parseEvidence(platform::playbackEvidenceJson(
        session, player::RoutePlan{}, player::PipelineStats{}, {}));
    CHECK(refill["session"]["terminalReason"] == "REFILL_TIMEOUT");

    media::SessionSnapshot other = session;
    other.terminalReason = player::TerminalReason::None;
    other.error = "pipeline error: decoder error";
    const json unknown = parseEvidence(platform::playbackEvidenceJson(
        other, player::RoutePlan{}, player::PipelineStats{}, {}));
    CHECK(unknown["session"]["terminalReason"].is_null());
}

TEST_CASE("m3 evidence publishes the track choosers' own transactions") {
    // An attempt that never asked for a switch: the audio group is null, not an
    // applied-looking track, and subtitles report the worker's unknowns.
    const media::SessionSnapshot idle;
    const json none = parseEvidence(
        platform::playbackEvidenceJson(idle, player::RoutePlan{}, player::PipelineStats{}, {}));
    CHECK(none.contains("tracks"));
    CHECK(none["tracks"]["audio"]["requested"].is_null());
    CHECK(none["tracks"]["audio"]["active"].is_null());
    CHECK(none["tracks"]["audio"]["revision"].is_null());
    CHECK(none["tracks"]["audio"]["state"].is_null());
    CHECK(none["tracks"]["audio"]["reason"].is_null());
    CHECK(none["tracks"]["subtitles"]["selected"].is_null());
    CHECK(none["tracks"]["subtitles"]["backend"] == "none");
    CHECK(none["tracks"]["subtitles"]["visible"] == false);
    CHECK(none["tracks"]["subtitles"]["error"].is_null());

    // A switch that could not be proven: the request and the refusal are facts,
    // while the active index still names the track that plays.
    player::AudioSelectionResult audio;
    audio.requestedIndex = 2;
    audio.activeIndex = 1;
    audio.revision = 4;
    audio.state = player::AudioSelectionState::Refused;
    audio.reason = "no accepted target audio near the reprime point";
    platform::EvidenceDiagnostics diagnostics;
    diagnostics.audioSelection = audio;
    media::SessionSnapshot session;
    session.subtitles.selected = 3;
    session.subtitles.backend = "ass";
    session.subtitles.revision = 2;
    session.subtitles.visible = true;
    const json refused =
        parseEvidence(platform::playbackEvidenceJson(session, player::RoutePlan{},
                                                     player::PipelineStats{}, diagnostics));
    CHECK(refused["tracks"]["audio"]["requested"] == 2);
    CHECK(refused["tracks"]["audio"]["active"] == 1);
    CHECK(refused["tracks"]["audio"]["revision"] == 4);
    CHECK(refused["tracks"]["audio"]["state"] == "refused");
    CHECK(refused["tracks"]["audio"]["reason"] ==
          "no accepted target audio near the reprime point");
    CHECK(refused["tracks"]["subtitles"]["selected"] == 3);
    CHECK(refused["tracks"]["subtitles"]["backend"] == "ass");
    CHECK(refused["tracks"]["subtitles"]["revision"] == 2);
    CHECK(refused["tracks"]["subtitles"]["visible"] == true);

    // Subtitles off is a state of its own, not an unknown one.
    session.subtitles.selected = -1;
    session.subtitles.backend = "none";
    session.subtitles.visible = false;
    const json off = parseEvidence(platform::playbackEvidenceJson(session, player::RoutePlan{},
                                                                 player::PipelineStats{}, {}));
    CHECK(off["tracks"]["subtitles"]["selected"].is_null());
    CHECK(off["tracks"]["subtitles"]["backend"] == "none");
}
