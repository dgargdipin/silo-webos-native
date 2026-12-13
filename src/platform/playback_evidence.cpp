#include "platform/playback_evidence.hpp"

#include <nlohmann/json.hpp>

#include "version.hpp"

namespace platform {
namespace {

using nlohmann::json;

json nullString(const std::string& value) {
    return value.empty() ? json(nullptr) : json(value);
}

json nullPositive(int value) {
    return value > 0 ? json(value) : json(nullptr);
}

json timingJson(const TimingSummary& t) {
    if (t.samples == 0) return nullptr; // no sample is not 0 ms
    return json{{"n", t.samples},
                {"avg", (double)t.totalNs / (double)t.samples / 1e6},
                {"p95", nullptr}, // not measured
                {"max", (double)t.maxNs / 1e6}};
}

const char* phaseName(media::SessionPhase phase) {
    switch (phase) {
        case media::SessionPhase::Idle: return "idle";
        case media::SessionPhase::Opening: return "opening";
        case media::SessionPhase::ChoosingAudio: return "choosingAudio";
        case media::SessionPhase::Preparing: return "preparing";
        case media::SessionPhase::Loading: return "loading";
        case media::SessionPhase::Starting: return "starting";
        case media::SessionPhase::Playing: return "playing";
        case media::SessionPhase::Pausing: return "pausing";
        case media::SessionPhase::Paused: return "paused";
        case media::SessionPhase::Seeking: return "seeking";
        case media::SessionPhase::Switching: return "switching";
        case media::SessionPhase::Draining: return "draining";
        case media::SessionPhase::Unloading: return "unloading";
        case media::SessionPhase::Terminal: return "terminal";
    }
    return "unknown";
}

json outcomeJson(media::SessionOutcome outcome) {
    switch (outcome) {
        case media::SessionOutcome::None: return nullptr;
        case media::SessionOutcome::NaturalEnd: return "naturalEnd";
        case media::SessionOutcome::UserStop: return "userStop";
        case media::SessionOutcome::Cancelled: return "cancelled";
        case media::SessionOutcome::Failed: return "failed";
    }
    return nullptr;
}

const char* cleanupName(media::CleanupResult cleanup) {
    switch (cleanup) {
        case media::CleanupResult::NotRequired: return "notRequired";
        case media::CleanupResult::Pending: return "pending";
        case media::CleanupResult::Succeeded: return "succeeded";
        case media::CleanupResult::Failed: return "failed";
    }
    return "notRequired";
}

const char* dispositionName(player::RouteDisposition disposition) {
    switch (disposition) {
        case player::RouteDisposition::Playable: return "playable";
        case player::RouteDisposition::AudioChoiceRequired: return "audioChoiceRequired";
        case player::RouteDisposition::Unsupported: return "unsupported";
    }
    return "unsupported";
}

json hdrTypeJson(const player::HdrMetadata& hdr) {
    // Only a transfer the stream declared is a fact; no metadata is unknown,
    // not SDR.
    if (hdr.colorTransfer == 16) return "HDR10";
    if (hdr.colorTransfer == 18) return "HLG";
    return nullptr;
}

} // namespace

std::string playbackEvidenceJson(const media::SessionSnapshot& session,
                                 const player::RoutePlan& route,
                                 const player::PipelineStats& stats,
                                 const EvidenceDiagnostics& diagnostics) {
    json pj;
    pj["schemaVersion"] = 1;

    // run: identity comes from compareArtifactIdentity, which publishes null
    // when either side of a hash is unavailable instead of a guessed match.
    json run = json::parse(player::runIdentityJson(diagnostics.run), nullptr, false);
    if (!run.is_object()) run = json::object();
    run["gitSha"] = std::string(silo::version());
    run["mode"] = nullString(diagnostics.mode);
    run["firmware"] = nullptr; // never observed by the player
    run["elapsedMs"] = diagnostics.elapsedMs < 0 ? json(nullptr) : json(diagnostics.elapsedMs);
    run["snapshotSeq"] = diagnostics.snapshotSeq;
    pj["run"] = std::move(run);

    // session: lifecycle outcome plus the exact EOS request/generation identity.
    const bool eosProven = player::eosCompletionProven(
        stats, stats.eosSettledRequest, stats.eosSettledGeneration);
    pj["session"] = {
        {"phase", phaseName(session.phase)},
        {"outcome", outcomeJson(session.outcome)},
        {"cleanup", cleanupName(session.cleanup)},
        {"cleanupError", nullString(session.cleanupError)},
        {"attempt", session.attempt},
        {"generation", stats.generation},
        {"segment", session.segment},
        {"disposition", dispositionName(session.disposition)},
        {"videoStream", session.videoStream >= 0 ? json(session.videoStream) : json(nullptr)},
        {"audioStream", session.audioStream >= 0 ? json(session.audioStream) : json(nullptr)},
        {"loaded", stats.loaded},
        {"playAccepted", stats.playAccepted},
        {"playingObserved", stats.playingObserved},
        {"startupFailed", stats.startupFailed},
        {"eosRequested", stats.eosRequested},
        {"eosCompleted", stats.eosCompleted},
        {"eosSettledRequest", stats.eosSettledRequest},
        {"eosSettledGeneration", stats.eosSettledGeneration},
        {"eosPending", stats.eosPending},
        {"eosProven", eosProven},
        {"unloadCompleted", stats.unloadCompleted},
        {"requestedPositionNs", session.requestedPositionNs},
        {"observedPositionNs", session.hasObservedPosition ? json(session.observedPositionNs)
                                                           : json(nullptr)},
        {"positionVerified", session.hasPosition},
        {"positionNs", session.hasPosition ? json(session.positionNs) : json(nullptr)},
        {"hasLanding", session.hasLanding},
        {"landingNs", session.hasLanding ? json(session.landingNs) : json(nullptr)},
        {"landingTargetNs", session.hasLanding ? json(session.landingTargetNs) : json(nullptr)},
        {"firstFrameSeen", session.firstFrameSeen},
        {"durationNs", session.durationNs > 0 ? json(session.durationNs) : json(nullptr)},
        {"error", nullString(session.error)},
    };

    // clock: presentation is only what the pipeline published.
    pj["clock"] = {
        {"presentationPtsNs", stats.hasPresentationPts ? json(stats.presentationPtsNs)
                                                       : json(nullptr)},
        {"frameReadyCount", stats.frameReady},
        {"fencedFrames", stats.fencedFrames},
        {"maxCallbackGapMs", stats.frameReady > 1 ? json(stats.maxCallbackGapMs) : json(nullptr)},
        {"playbackRate", nullptr}, // not measured
        {"droppedFrames", stats.droppedFrames},
    };

    // video: route facts plus the four independent HDR/DV evidence levels.
    const player::AudioCandidate* audioCandidate = nullptr;
    for (const player::AudioCandidate& candidate : route.audioCandidates)
        if (candidate.streamIndex == route.audio.streamIndex) audioCandidate = &candidate;
    pj["video"] = {
        {"streamIndex", route.videoStreamIndex >= 0 ? json(route.videoStreamIndex)
                                                    : json(nullptr)},
        {"sourceCodec", nullString(route.videoSourceCodec)},
        {"wireCodec", nullString(route.videoCodec)},
        {"profile", route.videoStreamIndex >= 0 ? json(route.videoProfile) : json(nullptr)},
        {"width", nullPositive(route.width)},
        {"height", nullPositive(route.height)},
        {"fpsRate", nullPositive(route.fpsRate)},
        {"fpsScale", nullPositive(route.fpsScale)},
        {"hdrType", hdrTypeJson(route.hdr)},
        {"dvProfile", route.dolbyProfile > 0 ? json(route.dolbyProfile) : json(nullptr)},
        {"dvCompatibilityId", route.hdr.dvCompatibilityId >= 0
                                  ? json(route.hdr.dvCompatibilityId)
                                  : json(nullptr)},
        {"elPresent", route.hdr.dvElPresent},
        {"rpuPresent", route.hdr.dvRpuPresent},
        {"hdr",
         {{"metadataPreserved", session.hdr.metadataPreserved},
          {"signallingAccepted", session.hdr.signallingAccepted},
          {"decodingObserved", session.hdr.decodingObserved},
          {"outputModeConfirmed", diagnostics.outputModeConfirmed.has_value()
                                      ? json(*diagnostics.outputModeConfirmed)
                                      : json(nullptr)}}},
        {"fedPackets", stats.fedVideoPackets},
        {"fedBytes", stats.fedVideoBytes},
        {"lastFedPtsNs", stats.hasLastFedVideoPts ? json(stats.lastFedVideoPtsNs) : json(nullptr)},
        {"feedFullCount", stats.feedBufferFull},
        {"maxFedEndNs", nullptr},   // the scheduler's accepted tail is not owned here
        {"leadMs", nullptr},        // ditto
        {"minLeadMs", nullptr},     // ditto
        {"queuePackets", nullptr},  // owned by the core, not published
        {"queueBytes", nullptr},
        {"maxFeedGapMs", nullptr},  // not measured
        {"exportedReady", diagnostics.exportedReady.has_value()
                              ? json(*diagnostics.exportedReady)
                              : json(nullptr)},
    };

    pj["audio"] = {
        {"streamIndex", route.audio.streamIndex >= 0 ? json(route.audio.streamIndex)
                                                     : json(nullptr)},
        {"sourceCodec", nullString(route.audio.sourceCodec)},
        {"wireCodec", nullString(route.audio.wireCodec)},
        {"profile", nullptr}, // not carried by the route
        {"sampleRateHz", audioCandidate ? nullPositive(audioCandidate->sampleRate)
                                        : json(nullptr)},
        {"channels", audioCandidate ? nullPositive(audioCandidate->channels) : json(nullptr)},
        {"layout", nullptr},   // not exposed by the demuxer
        {"framing", nullptr},  // not carried by the route
        {"route", !route.audio.attached() ? json("none")
                  : route.audio.softwareOutput ? json("software")
                                               : json("passthrough")},
        {"trackSelected", route.audio.streamIndex >= 0 ? json(route.audio.streamIndex)
                                                       : json(nullptr)},
        {"fedPackets", stats.fedAudioPackets},
        {"fedBytes", stats.fedAudioBytes},
        {"lastFedPtsNs", stats.hasLastFedAudioPts ? json(stats.lastFedAudioPtsNs) : json(nullptr)},
        {"feedFullCount", stats.feedBufferFull},
        {"maxFedEndNs", nullptr},
        {"leadMs", nullptr},
        {"minLeadMs", nullptr},
        {"queuePackets", nullptr},
        {"queueBytes", nullptr},
        {"maxFeedGapMs", nullptr},
        {"bufferUsedBytes", nullptr},   // not observable
        {"bufferTotalBytes", nullptr},  // not observable
        {"presentedPtsNs", nullptr},    // independent audio clock unobservable
    };

    json events = json::array();
    for (const player::PipelineEvent& event : stats.recentEventRecords) {
        events.push_back({{"seq", event.seq},
                          {"timestampMs", event.timestampMs},
                          {"generation", event.generation},
                          {"type", event.type},
                          {"numValue", event.numValue},
                          {"text", event.text}});
    }
    pj["pipeline"] = {
        {"bufferLowCount", nullptr}, // firmware does not identify the stream
        {"bufferFullCount", stats.bufferFullEvents},
        {"feedErrors", stats.feedErrors},
        {"errors", stats.errors},
        {"firstError", nullString(stats.firstError)},
        {"lastError", nullString(stats.lastError)},
        {"recentEvents", std::move(events)},
    };

    pj["timing"] = {
        {"loopMs", timingJson(diagnostics.loopMs)},
        {"renderMs", timingJson(diagnostics.renderMs)},
        {"swapMs", timingJson(diagnostics.swapMs)},
        {"demuxMs", timingJson(diagnostics.demuxMs)},
        {"feedMs", timingJson(diagnostics.feedMs)},
    };

    // Callback text and error text are untrusted: replace invalid UTF-8
    // instead of throwing on the frame thread.
    return pj.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

void PlaybackEvidence::observe(const media::SessionSnapshot& snapshot,
                               const player::RoutePlan& route,
                               const player::PipelineStats& stats) {
    // A retained terminal record is only replaced by a newer attempt, never
    // by the idle snapshot that follows teardown.
    if (frozen_ && snapshot.attempt <= snapshot_.attempt) return;
    snapshot_ = snapshot;
    route_ = route;
    stats_ = stats;
    frozen_ = snapshot.phase == media::SessionPhase::Terminal &&
              snapshot.cleanup != media::CleanupResult::Pending;
}

} // namespace platform
