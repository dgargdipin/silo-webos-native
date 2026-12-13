#include <doctest.h>

#include <nlohmann/json.hpp>
#include <string>

#include "platform/playback_evidence.hpp"

namespace {

using nlohmann::json;

json parseEvidence(const std::string& text) {
    const json parsed = json::parse(text, nullptr, false);
    REQUIRE_FALSE(parsed.is_discarded());
    return parsed;
}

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
         {"run", "session", "clock", "video", "audio", "pipeline", "timing"})
        CHECK(j.contains(group));

    CHECK(j["session"]["phase"] == "idle");
    CHECK(j["session"]["outcome"].is_null());
    CHECK(j["session"]["cleanup"] == "notRequired");
    CHECK(j["session"]["positionNs"].is_null());
    CHECK(j["session"]["observedPositionNs"].is_null());
    CHECK(j["session"]["landingNs"].is_null());
    CHECK(j["session"]["durationNs"].is_null());
    CHECK_FALSE(j["session"]["loaded"].get<bool>());
    CHECK_FALSE(j["session"]["playAccepted"].get<bool>());
    CHECK_FALSE(j["session"]["eosProven"].get<bool>());

    CHECK(j["run"]["id"].is_null());
    CHECK(j["run"]["binarySha256"].is_null());
    CHECK(j["run"]["binarySha256Match"].is_null());
    CHECK(j["run"]["firmware"].is_null());
    CHECK(j["run"]["elapsedMs"].is_null());

    CHECK(j["clock"]["presentationPtsNs"].is_null());
    CHECK(j["clock"]["maxCallbackGapMs"].is_null());
    CHECK(j["clock"]["playbackRate"].is_null());

    CHECK(j["video"]["streamIndex"].is_null());
    CHECK(j["video"]["sourceCodec"].is_null());
    CHECK(j["video"]["width"].is_null());
    CHECK(j["video"]["hdrType"].is_null());
    CHECK_FALSE(j["video"]["hdr"]["signallingAccepted"].get<bool>());
    CHECK(j["video"]["hdr"]["outputModeConfirmed"].is_null());
    CHECK(j["video"]["exportedReady"].is_null());

    CHECK(j["audio"]["streamIndex"].is_null());
    CHECK(j["audio"]["sourceCodec"].is_null());
    CHECK(j["audio"]["sampleRateHz"].is_null());
    CHECK(j["audio"]["presentedPtsNs"].is_null());

    CHECK(j["pipeline"]["firstError"].is_null());
    CHECK(j["pipeline"]["lastError"].is_null());

    for (const char* timing : {"loopMs", "renderMs", "swapMs", "demuxMs", "feedMs"})
        CHECK(j["timing"][timing].is_null());

    // No delivery URI (or a credential in one) can reach /state from here.
    CHECK(text.find("http") == std::string::npos);
}

TEST_CASE("m3 evidence keeps a retained terminal record after cleanup") {
    media::SessionSnapshot session;
    session.phase = media::SessionPhase::Terminal;
    session.outcome = media::SessionOutcome::Failed;
    session.cleanup = media::CleanupResult::Succeeded;
    session.attempt = 3;
    session.segment = 7;
    session.error = "pipeline error: decoder error";
    session.hasPosition = true;
    session.positionVerified = true;
    session.positionNs = 9000000000LL;
    session.hasObservedPosition = true;
    session.observedPositionNs = 9000000000LL;
    session.firstFrameSeen = true;
    session.hdr.metadataPreserved = true;
    session.hdr.signallingAccepted = true;
    session.hdr.decodingObserved = true;

    player::RoutePlan route;
    route.videoStreamIndex = 0;
    route.videoSourceCodec = "hevc";
    route.videoCodec = "H265";
    route.videoProfile = 2;
    route.width = 3840;
    route.height = 2160;
    route.audio.streamIndex = 1;
    route.audio.sourceCodec = "eac3";
    route.audio.wireCodec = "AC3 PLUS";

    player::PipelineStats stats;
    stats.generation = 7;
    stats.frameReady = 12;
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
    CHECK(j["session"]["eosRequested"] == 4);
    CHECK(j["session"]["eosSettledRequest"] == 4);
    CHECK(j["session"]["eosSettledGeneration"] == 7);
    CHECK(j["session"]["eosProven"]);
    CHECK(j["session"]["error"] == "pipeline error: decoder error");
    CHECK(j["session"]["positionNs"] == 9000000000LL);
    CHECK(j["clock"]["presentationPtsNs"] == 9000000000LL);
    CHECK(j["pipeline"]["firstError"] == "decoder error");
    CHECK(j["pipeline"]["errors"] == 1);

    // Route facts and the four evidence levels survive the teardown too.
    CHECK(j["video"]["sourceCodec"] == "hevc");
    CHECK(j["video"]["width"] == 3840);
    CHECK(j["video"]["profile"] == 2);
    CHECK(j["video"]["hdr"]["metadataPreserved"]);
    CHECK(j["video"]["hdr"]["signallingAccepted"]);
    CHECK(j["video"]["hdr"]["decodingObserved"]);
    CHECK(j["video"]["hdr"]["outputModeConfirmed"].is_null()); // never inferred
    CHECK(j["audio"]["sourceCodec"] == "eac3");
    CHECK(j["audio"]["wireCodec"] == "AC3 PLUS");
    CHECK(j["audio"]["route"] == "passthrough");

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
    stats.unloadCompleted = 1;
    session.cleanup = media::CleanupResult::Succeeded;
    evidence.observe(session, player::RoutePlan{}, stats);
    CHECK(evidence.retained());
    const json j = parseEvidence(evidence.json(platform::EvidenceDiagnostics{}));
    CHECK(j["session"]["outcome"] == "naturalEnd");
    CHECK(j["session"]["cleanup"] == "succeeded");
    CHECK(j["session"]["unloadCompleted"] == 1);
}
