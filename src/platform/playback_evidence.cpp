#include "platform/playback_evidence.hpp"
#include "player/earc_audio_webos.hpp"

#include <nlohmann/json.hpp>

#include "media/redact.hpp"
#include "version.hpp"

namespace platform {
namespace {

using nlohmann::json;

json nullString(const std::string& value) {
    return value.empty() ? json(nullptr) : json(value);
}

// Error and event text is untrusted: every URI-shaped token inside it loses
// its userinfo and query values before it reaches /state.
json nullText(const std::string& value) {
    return value.empty() ? json(nullptr) : json(media::redactText(value));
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
        case media::SessionPhase::AwaitingStartDecision: return "awaitingStartDecision";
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

// What was submitted to the pipeline, not what the receiver does with it:
// a native wire route is elementary submission, not proven passthrough.
const char* plannedAudioRoute(const player::AudioRoute& route) {
    if (!route.attached()) return "none";
    if (route.earcBypass) return "earcBypass";
    return route.softwareOutput ? "software" : "nativeElementary";
}

const char* dispositionName(player::RouteDisposition disposition) {
    switch (disposition) {
        case player::RouteDisposition::Playable: return "playable";
        case player::RouteDisposition::AudioChoiceRequired: return "audioChoiceRequired";
        case player::RouteDisposition::Unsupported: return "unsupported";
    }
    return "unsupported";
}

json noticeJson(const std::optional<NoticeEvidence>& notice) {
    if (!notice) return nullptr;
    json actions = json::array();
    for (const std::string& action : notice->recoveryActions) actions.push_back(action);
    return json{{"kind", notice->kind},
                {"reasonCode", nullString(notice->reasonCode)},
                {"operationId", nullString(notice->operationId)},
                {"attempt", notice->attempt},
                {"ageMs", notice->ageMs},
                {"recoveryActions", std::move(actions)}};
}

json hdrTypeJson(const player::HdrMetadata& hdr) {
    // Only a transfer the stream declared is a fact; no metadata is unknown,
    // not SDR.
    if (hdr.colorTransfer == 16) return "HDR10";
    if (hdr.colorTransfer == 18) return "HLG";
    return nullptr;
}

// The audio switch transaction's own vocabulary.
const char* audioSelectionName(player::AudioSelectionState state) {
    switch (state) {
        case player::AudioSelectionState::Idle: return "idle";
        case player::AudioSelectionState::Pending: return "pending";
        case player::AudioSelectionState::Applied: return "applied";
        case player::AudioSelectionState::Refused: return "refused";
        case player::AudioSelectionState::Restoring: return "restoring";
        case player::AudioSelectionState::Failed: return "failed";
    }
    return "idle";
}

// Whether the route's declaration reached the adapter at all. The adapter
// establishes Pending from the Load transaction BEFORE the Load ABI call, so
// any state but NotRequested means a declaration was submitted; NotRequested
// is the route declaring nothing, not an unavailable answer.
json declarationSubmittedJson(const player::PipelineStats& stats) {
    return stats.hdrState == player::HdrSignalling::NotRequested ? json(false) : json(true);
}

// Only Accepted/Failed answer the firmware's verdict. A payload that is still
// only stored has no answer yet, and a route with no declaration has none to
// ask for: both stay null instead of reading as a refusal.
json declarationAcceptedJson(const player::PipelineStats& stats) {
    switch (stats.hdrState) {
        case player::HdrSignalling::Accepted: return true;
        case player::HdrSignalling::Failed: return false;
        case player::HdrSignalling::Pending:
        case player::HdrSignalling::NotRequested: return nullptr;
    }
    return nullptr;
}

} // namespace

PlaybackHoldDiagnostics playbackHoldFromCore(const player::CoreSnapshot& snapshot, int64_t nowNs,
                                            std::optional<double> videoBitrateBitsPerSecond) {
    PlaybackHoldDiagnostics hold;
    hold.reason = snapshot.holdReason;
    if (snapshot.holdReason != player::HoldReason::None && snapshot.holdSinceNs > 0) {
        const int64_t elapsedNs = nowNs - snapshot.holdSinceNs;
        hold.sinceMs = elapsedNs > 0 ? elapsedNs / 1000000 : 0;
    }
    hold.count = snapshot.holdCount;
    hold.bufferedVideoBytes = snapshot.bufferedVideoBytes;
    hold.bufferedAudioBytes = snapshot.bufferedAudioBytes;
    hold.videoBitrateBitsPerSecond = videoBitrateBitsPerSecond;
    hold.underruns = snapshot.underruns;
    return hold;
}

PlaybackHoldDiagnostics playbackHoldFromSession(const media::SessionSnapshot& snapshot,
                                                int64_t nowNs,
                                                std::optional<double> videoBitrateBitsPerSecond) {
    PlaybackHoldDiagnostics hold;
    hold.reason = snapshot.holdReason;
    if (snapshot.holdReason != player::HoldReason::None && snapshot.holdSinceNs > 0) {
        const int64_t elapsedNs = nowNs - snapshot.holdSinceNs;
        hold.sinceMs = elapsedNs > 0 ? elapsedNs / 1000000 : 0;
    }
    hold.count = snapshot.holdCount;
    hold.bufferedVideoBytes =
        snapshot.bufferedVideoBytes > 0
            ? std::optional<uint64_t>(static_cast<uint64_t>(snapshot.bufferedVideoBytes))
            : std::optional<uint64_t>(0);
    hold.bufferedAudioBytes =
        snapshot.bufferedAudioBytes > 0
            ? std::optional<uint64_t>(static_cast<uint64_t>(snapshot.bufferedAudioBytes))
            : std::optional<uint64_t>(0);
    hold.videoBitrateBitsPerSecond = videoBitrateBitsPerSecond;
    hold.underruns = snapshot.underruns;
    return hold;
}

std::string playbackEvidenceJson(const media::SessionSnapshot& session,
                                 const player::RoutePlan& route,
                                 const player::PipelineStats& stats,
                                 const EvidenceDiagnostics& diagnostics) {
    json pj;
    pj["schemaVersion"] = 1;

    // An adapter sample exists only after this attempt reached the adapter's
    // Load: without one (opening, refused open, no pipeline) every counter
    // below is unmeasured and published null, never a measured-looking 0/false.
    const bool adapter = stats.loads > 0;
    const auto measured = [adapter](uint64_t value) {
        return adapter ? json(value) : json(nullptr);
    };
    const auto measuredBool = [adapter](bool value) {
        return adapter ? json(value) : json(nullptr);
    };
    const auto measuredPts = [adapter](bool has, int64_t value) {
        return adapter && has ? json(value) : json(nullptr);
    };

    // run: identity comes from compareArtifactIdentity, which publishes null
    // when either side of a hash is unavailable instead of a guessed match.
    json run = json::parse(player::runIdentityJson(diagnostics.run), nullptr, false);
    if (!run.is_object()) run = json::object();
    run["gitSha"] = std::string(silo::version());
    run["mode"] = nullString(diagnostics.mode);
    run["transportMode"] = nullString(diagnostics.transportMode);
    run["firmware"] = nullptr; // never observed by the player
    run["elapsedMs"] = diagnostics.elapsedMs < 0 ? json(nullptr) : json(diagnostics.elapsedMs);
    run["snapshotSeq"] = diagnostics.snapshotSeq;
    pj["run"] = std::move(run);

    // session: lifecycle outcome plus the exact EOS request/generation identity.
    const bool eosProven = adapter && player::eosCompletionProven(
                                           stats, stats.eosSettledRequest, stats.eosSettledGeneration);
    pj["session"] = {
        {"phase", phaseName(session.phase)},
        {"outcome", outcomeJson(session.outcome)},
        {"cleanup", cleanupName(session.cleanup)},
        {"cleanupError", nullText(session.cleanupError)},
        {"attempt", session.attempt},
        {"generation", measured(stats.generation)},
        {"segment", adapter ? json(session.segment) : json(nullptr)},
        // No decision before the probe inventory: the attempt is undecided.
        {"disposition", session.dispositionKnown ? json(dispositionName(session.disposition))
                                                 : json(nullptr)},
        {"videoStream", session.videoStream >= 0 ? json(session.videoStream) : json(nullptr)},
        {"audioStream", session.audioStream >= 0 ? json(session.audioStream) : json(nullptr)},
        // Current transport state, distinct from the historical loads below.
        {"loaded", measuredBool(stats.loaded)},
        {"loadCompleted", measured(stats.loadCompleted)},
        {"playAccepted", measuredBool(stats.playAccepted)},
        {"playingObserved", measuredBool(stats.playingObserved)},
        // Resume evidence: unset when the attempt never resumed, so an idle
        // attempt is not published as a measured resume.
        {"resumeCallbackBase", diagnostics.resumeCallbackBase
                                   ? json(*diagnostics.resumeCallbackBase)
                                   : json(nullptr)},
        {"resumePending", diagnostics.resumePending ? json(*diagnostics.resumePending)
                                                    : json(nullptr)},
        // What the attempt's resume identity is worth: a weak identity is never
        // published as a verified one.
        {"identityStrength", diagnostics.identityStrength
                                 ? json(media::identityStrengthName(*diagnostics.identityStrength))
                                 : json(nullptr)},
        {"startupFailed", measuredBool(stats.startupFailed)},
        {"eosRequested", measured(stats.eosRequested)},
        {"eosCompleted", measured(stats.eosCompleted)},
        {"eosSettledRequest", measured(stats.eosSettledRequest)},
        {"eosSettledGeneration", measured(stats.eosSettledGeneration)},
        {"eosPending", measured(stats.eosPending)},
        {"eosProven", adapter ? json(eosProven) : json(nullptr)},
        {"unloadCompleted", measured(stats.unloadCompleted)},
        {"requestedPositionNs", session.requestedPositionNs},
        {"observedPositionNs", session.hasObservedPosition ? json(session.observedPositionNs)
                                                           : json(nullptr)},
        // The observed sample's segment is only known once the position is
        // qualified for the current segment; positionVerified stays the gate
        // a current-segment consumer must apply.
        {"observedPositionSegment", session.hasPosition && session.positionVerified
                                        ? json(session.segment)
                                        : json(nullptr)},
        {"positionVerified", session.hasPosition},
        {"positionNs", session.hasPosition ? json(session.positionNs) : json(nullptr)},
        {"hasLanding", session.hasLanding},
        {"landingNs", session.hasLanding ? json(session.landingNs) : json(nullptr)},
        {"landingTargetNs", session.hasLanding ? json(session.landingTargetNs) : json(nullptr)},
        {"firstFrameSeen", session.firstFrameSeen},
        {"durationNs", session.durationNs > 0 ? json(session.durationNs) : json(nullptr)},
        {"error", nullText(session.error)},
        // Typed terminal reason: null until a named core decision ended the
        // attempt (REFILL_TIMEOUT for the involuntary 20 s refill deadline).
        {"terminalReason", session.terminalReason == player::TerminalReason::None
                               ? json(nullptr)
                               : json(player::terminalReasonName(session.terminalReason))},
    };

    // clock: presentation is only what the pipeline published.
    pj["clock"] = {
        {"presentationPtsNs", measuredPts(stats.hasPresentationPts, stats.presentationPtsNs)},
        {"frameReadyCount", measured(stats.frameReady)},
        {"fencedFrames", measured(stats.fencedFrames)},
        {"maxCallbackGapMs", adapter && stats.frameReady > 1 ? json(stats.maxCallbackGapMs)
                                                             : json(nullptr)},
        {"playbackRate", nullptr}, // not measured
        {"droppedFrames", measured(stats.droppedFrames)},
    };

    // video: route facts plus the six independent HDR/DV observations.
    const player::AudioCandidate* audioCandidate = nullptr;
    for (const player::AudioCandidate& candidate : route.audioCandidates)
        if (candidate.streamIndex == route.audio.streamIndex) audioCandidate = &candidate;
    // A route fact is not a DV configuration claim: EL/RPU are unknown unless
    // the route carried a DV config.
    const bool dvConfigured = route.dolbyProfile > 0 || route.hdr.dvCompatibilityId >= 0;
    pj["video"] = {
        {"streamIndex", route.videoStreamIndex >= 0 ? json(route.videoStreamIndex)
                                                    : json(nullptr)},
        {"sourceCodec", nullString(route.videoSourceCodec)},
        {"wireCodec", nullString(route.videoCodec)},
        {"profile", (route.videoStreamIndex >= 0 && route.videoProfile >= 0)
                        ? json(route.videoProfile)
                        : json(nullptr)},
        {"width", nullPositive(route.width)},
        {"height", nullPositive(route.height)},
        {"fpsRate", nullPositive(route.fpsRate)},
        {"fpsScale", nullPositive(route.fpsScale)},
        {"hdrType", hdrTypeJson(route.hdr)},
        {"dvProfile", route.dolbyProfile > 0 ? json(route.dolbyProfile) : json(nullptr)},
        {"dvCompatibilityId", route.hdr.dvCompatibilityId >= 0
                                  ? json(route.hdr.dvCompatibilityId)
                                  : json(nullptr)},
        {"elPresent", dvConfigured ? json(route.hdr.dvElPresent) : json(nullptr)},
        {"rpuPresent", dvConfigured ? json(route.hdr.dvRpuPresent) : json(nullptr)},
        {"hdr",
         // Six independent observations, each from its own signal: what the
         // source declared, whether the encoded stream still carried it,
         // whether a declaration was submitted and what the firmware answered,
         // frames observed on this route, and the panel/receiver mode. None is
         // derived from another; an observation nobody made stays null.
         {{"sourceMetadata", route.videoStreamIndex >= 0
                                  ? json(player::hdrMetadataObserved(route.hdr))
                                  : json(nullptr)},
          // Nothing inspects the fed elementary stream after Annex-B conversion.
          {"encodedMetadataRetained", nullptr},
          {"declarationSubmitted", adapter ? declarationSubmittedJson(stats) : json(nullptr)},
          {"declarationAccepted", adapter ? declarationAcceptedJson(stats) : json(nullptr)},
          {"decodingObserved", adapter ? json(stats.frameReady > 0) : json(nullptr)},
          {"outputModeConfirmed", session.hdr.outputModeConfirmed
                                      ? json(*session.hdr.outputModeConfirmed)
                                      : json(nullptr)}}},
        {"fedPackets", measured(stats.fedVideoPackets)},
        {"fedBytes", measured(stats.fedVideoBytes)},
        {"lastFedPtsNs", measuredPts(stats.hasLastFedVideoPts, stats.lastFedVideoPtsNs)},
        {"feedFullCount", nullptr}, // firmware does not attribute a refusal to a stream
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
        {"profile", nullptr}, // aacInfo.profile is published inside framing
        {"sampleRateHz", audioCandidate ? nullPositive(audioCandidate->sampleRate)
                                        : json(nullptr)},
        {"channels", audioCandidate ? nullPositive(audioCandidate->channels) : json(nullptr)},
        {"layout", nullptr},   // not exposed by the demuxer
        {"framing", nullString(route.audio.optInfoJson)},
        // What Silo submits: software output or native elementary packets.
        // Receiver passthrough is not an observed fact.
        {"route", plannedAudioRoute(route.audio)},
        {"passthrough", nullptr},
        {"acceptedStreamIndex", nullptr}, // accepted-track evidence is not published
        {"fedPackets", measured(stats.fedAudioPackets)},
        {"fedBytes", measured(stats.fedAudioBytes)},
        {"lastFedPtsNs", measuredPts(stats.hasLastFedAudioPts, stats.lastFedAudioPtsNs)},
        {"feedFullCount", nullptr}, // aggregate only, see pipeline.feedBufferFullCount
        {"maxFedEndNs", nullptr},
        {"leadMs", nullptr},
        {"minLeadMs", nullptr},
        {"queuePackets", nullptr},
        {"queueBytes", nullptr},
        {"maxFeedGapMs", nullptr},
        {"bufferUsedBytes", stats.audioBufferUsedBytes >= 0
                                ? json(stats.audioBufferUsedBytes)
                                : json(nullptr)},
        {"bufferTotalBytes", stats.audioBufferTotalBytes >= 0
                                 ? json(stats.audioBufferTotalBytes)
                                 : json(nullptr)},
        {"presentedPtsNs", nullptr},    // independent audio clock unobservable
        {"earc",
         [&] {
             const player::EarcCapabilitySnapshot cap = player::earcCapabilitySnapshot();
             return json{
                 {"state", stats.earcState},
                 {"reason", nullString(stats.earcReason)},
                 {"buffers", stats.earcBuffers},
                 {"converterUid", stats.earcConverterUid},
                 {"mixed", stats.earcMixed},
                 {"hwOk", cap.hwOk},
                 {"ctlOk", cap.ctlOk},
                 {"ipcOk", cap.ipcOk},
                 {"gstSinkOk", cap.gstSinkOk},
                 {"eARCActive", cap.eARCActive},
                 {"arcActivation", nullString(cap.arcActivation)},
                 {"digitalPassThrough", cap.digitalPassThrough},
                 {"soundOutputDigital", nullString(cap.soundOutputDigital)},
                 {"supportsTrueHD", cap.supportsTrueHD},
                 {"formats", nullString(cap.formatsCsv)},
             };
         }()},
    };

    // seq is the adapter's raw event id; the mapped type is published beside
    // it and the free-form text is redacted like every other diagnostic string.
    json events = json::array();
    for (const player::PipelineEvent& event : stats.recentEventRecords) {
        events.push_back({{"seq", event.seq},
                          {"timestampMs", event.timestampMs},
                          {"generation", event.generation},
                          {"type", event.type},
                          {"numValue", event.numValue},
                          {"text", media::redactText(event.text)}});
    }
    json startupEvents = json::array();
    for (const player::PipelineEvent& event : stats.startupEvents) {
        startupEvents.push_back({{"seq", event.seq},
                                 {"timestampMs", event.timestampMs},
                                 {"generation", event.generation},
                                 {"type", event.type},
                                 {"numValue", event.numValue},
                                 {"text", media::redactText(event.text)}});
    }
    pj["pipeline"] = {
        {"bufferLowCount", nullptr}, // firmware does not identify the stream
        // Genuine PLAYING callbacks the adapter published: the baseline a
        // transport resume is measured against.
        {"playingCallbacks", measured(stats.playingCallbacks)},
        // Aggregate counters, published once instead of once per stream.
        {"bufferFullCount", measured(stats.bufferFullEvents)},
        {"feedBufferFullCount", measured(stats.feedBufferFull)},
        {"feedErrors", measured(stats.feedErrors)},
        {"startupEvents", std::move(startupEvents)},
        {"errors", measured(stats.errors)},
        {"firstError", nullText(stats.firstError)},
        {"lastError", nullText(stats.lastError)},
        {"felProbeLoad", nullText(stats.felProbeLoad)},
        {"felProbeActive", nullText(stats.felProbeActive)},
        {"dvFelState", stats.dvFelState},
        {"dvFelReason", nullText(stats.dvFelReason)},
        {"dvFelUnits", stats.dvFelUnits},
        {"dvFelEnhanced", stats.dvFelEnhanced},
        {"dvFelFallbackUnits", stats.dvFelFallbackUnits},
        {"recentEvents", std::move(events)},
    };

    // Transport evidence of the attempt's HTTP source. Null for a local source
    // or a producer that does not measure; inside a measured group the rolling
    // average is null until at least one transfer completed.
    json io = nullptr;
    if (session.io) {
        const player::RangeAvio::Stats& transport = *session.io;
        io = json{{"bytesRead", transport.bytesRead},
                  {"bytesTransferred", transport.bytesTransferred},
                  {"windows", transport.windows},
                  {"prefetchedWindows", transport.prefetchedWindows},
                  {"waitMs", (double)transport.waitNs / 1e6},
                  {"copyMs", (double)transport.copyNs / 1e6},
                  {"averageBytesPerSecond", transport.windows > 0
                                                      ? json(transport.averageBytesPerSecond)
                                                      : json(nullptr)},
                  {"rollingWindows", transport.rollingWindows},
                  {"windowBytes", transport.windowBytes},
                  {"transportMode", nullString(transport.transportMode)},
                  {"lane2State", nullString(transport.lane2State)},
                  {"parallelReadActive", transport.parallelReadActive},
                  // The only permitted active label; no "2x faster" or
                  // guaranteed-smooth claim is ever derived.
                  {"parallelReadLabel", nullString(transport.parallelReadLabel)},
                  {"observedBytesPerSecond",
                   transport.singleLaneSamples + transport.dualLaneSamples > 0 ||
                           transport.observedBytesPerSecond > 0
                       ? json(transport.observedBytesPerSecond)
                       : json(nullptr)},
                  {"singleLaneSampleBytesPerSecond",
                   transport.singleLaneSamples > 0
                       ? json(transport.singleLaneSampleBytesPerSecond)
                       : json(nullptr)},
                  {"dualLaneSampleBytesPerSecond",
                   transport.dualLaneSamples > 0
                       ? json(transport.dualLaneSampleBytesPerSecond)
                       : json(nullptr)},
                  {"cleanSequentialWindows", transport.cleanSequentialWindows},
                  {"lane2",
                   {{"opens", transport.lane2Opens},
                    {"keeps", transport.lane2Keeps},
                    {"locks", transport.lane2Locks},
                    {"parks", transport.lane2Parks},
                    {"samples",
                     {{"single", transport.singleLaneSamples},
                      {"dual", transport.dualLaneSamples}}},
                    {"lastReason", nullString(transport.lastLane2Reason)},
                    {"lastSampleResult", nullString(transport.lastSampleResult)},
                    {"windows", transport.lane2Windows},
                    {"bytesTransferred", transport.lane2BytesTransferred},
                    {"lastAuxiliaryStatus",
                     transport.lastAuxiliaryStatus > 0
                         ? json(transport.lastAuxiliaryStatus)
                         : json(nullptr)}}},
                  {"cacheUsedBytes", transport.cacheUsedBytes},
                  {"cacheCeilingBytes", transport.cacheCeilingBytes > 0
                                            ? json(transport.cacheCeilingBytes)
                                            : json(nullptr)},
                  {"contiguousValidatedBytes", transport.contiguousValidatedBytes},
                  {"retries", transport.retries},
                  {"transientFailures", transport.transientFailures},
                  {"lastTransientStatus", transport.lastTransientStatus > 0
                                              ? json(transport.lastTransientStatus)
                                              : json(nullptr)},
                  {"consecutiveFailures", transport.consecutiveFailures},
                  {"httpCode", transport.httpCode > 0 ? json(transport.httpCode) : json(nullptr)},
                  {"pos", transport.pos},
                  {"windowPos", transport.windowPos},
                  {"wantStart", transport.wantStart},
                  {"readyStart", transport.readyStart},
                  {"inFlight", transport.inFlight},
                  {"ready", transport.ready},
                  {"grantTerminal", transport.grantTerminal},
                  {"transportTerminal", transport.transportTerminal},
                  {"renewalInFlight", transport.renewalInFlight},
                  {"lastError", nullString(transport.lastError)}};
    }
    pj["io"] = std::move(io);

    pj["timing"] = {
        {"loopMs", timingJson(diagnostics.loopMs)},
        {"renderMs", timingJson(diagnostics.renderMs)},
        {"swapMs", timingJson(diagnostics.swapMs)},
        {"demuxMs", timingJson(diagnostics.demuxMs)},
        {"feedMs", timingJson(diagnostics.feedMs)},
    };

    // hold: the cushion/hold state machine's observations. Null for every fact
    // not observed; bufferedSeconds requires BOTH queued video bytes and a
    // container bitrate that was actually parsed, so it stays null otherwise.
    json hold = {{"reason", nullptr},
                 {"sinceMs", nullptr},
                 {"count", nullptr},
                 {"bufferedBytes", {{"video", nullptr}, {"audio", nullptr}}},
                 {"bufferedSeconds", nullptr},
                 {"underruns", nullptr}};
    if (diagnostics.hold) {
        const PlaybackHoldDiagnostics& h = *diagnostics.hold;
        if (h.reason) hold["reason"] = player::holdReasonName(*h.reason);
        if (h.sinceMs) hold["sinceMs"] = *h.sinceMs;
        if (h.count) hold["count"] = *h.count;
        if (h.bufferedVideoBytes) hold["bufferedBytes"]["video"] = *h.bufferedVideoBytes;
        if (h.bufferedAudioBytes) hold["bufferedBytes"]["audio"] = *h.bufferedAudioBytes;
        if (h.bufferedVideoBytes && h.videoBitrateBitsPerSecond &&
            *h.videoBitrateBitsPerSecond > 0.0) {
            hold["bufferedSeconds"] = double(*h.bufferedVideoBytes) /
                                       (*h.videoBitrateBitsPerSecond / 8.0);
        }
        if (h.underruns) hold["underruns"] = *h.underruns;
        // The per-lane queue fields the schema already owns publish the same
        // reported queue bytes when the core measured them.
        if (h.bufferedVideoBytes) pj["video"]["queueBytes"] = *h.bufferedVideoBytes;
        if (h.bufferedAudioBytes) pj["audio"]["queueBytes"] = *h.bufferedAudioBytes;
    }
    pj["hold"] = std::move(hold);

    // subtitles: the worker's own published facts, published verbatim. A fact it
    // did not observe stays null there, so an attempt that never selected a
    // track answers selected/clockNs/cueStartNs/cueEndNs/rect/error as null and
    // backend as "none" instead of a plausible-looking default.
    pj["subtitles"] =
        json::parse(player::subtitleStateJson(session.subtitles), nullptr, false);

    // tracks: the two choosers, each from its own transaction. audio separates
    // what the viewer asked for from the track the pipeline is proven to decode
    // (a request is never an applied track); subtitles repeat the worker's
    // facts beside the A/V group so one object answers both choosers.
    const json audio = diagnostics.audioSelection
                           ? json{{"requested", diagnostics.audioSelection->requestedIndex >= 0
                                                     ? json(diagnostics.audioSelection->requestedIndex)
                                                     : json(nullptr)},
                                  {"active", diagnostics.audioSelection->activeIndex >= 0
                                                 ? json(diagnostics.audioSelection->activeIndex)
                                                 : json(nullptr)},
                                  {"revision", diagnostics.audioSelection->revision},
                                  {"state", audioSelectionName(
                                                diagnostics.audioSelection->state)},
                                  {"reason", nullText(diagnostics.audioSelection->reason)}}
                           : json{{"requested", nullptr},
                                  {"active", nullptr},
                                  {"revision", nullptr},
                                  {"state", nullptr},
                                  {"reason", nullptr}};
    pj["tracks"] = {
        {"audio", std::move(audio)},
        {"subtitles",
         {{"selected", session.subtitles.selected >= 0 ? json(session.subtitles.selected)
                                                      : json(nullptr)},
          {"backend", session.subtitles.backend},
          {"revision", session.subtitles.revision},
          {"visible", session.subtitles.visible},
          {"error", session.subtitles.error == player::SubtitleError::None
                        ? json(nullptr)
                        : json(player::subtitleErrorName(session.subtitles.error))}}},
    };

    pj["notice"] = noticeJson(diagnostics.notice);

    // Ether direct-play evidence: three separate stages. Only Playing permits
    // the "Direct Play - Original file" claim; no DV P7 reconstruction or
    // zero-transformation claim is ever derived here. Fields are the safe pin
    // and redacted failure/detail only; never a media URL, raw validator,
    // renewal handle or bearer credential.
    {
        const media::DirectPlayEvidence& dp = session.directPlay;
        json direct = nullptr;
        if (dp.active) {
            const char* stage = "selected";
            if (dp.playing)
                stage = "playing";
            else if (dp.bytesVerified)
                stage = "bytesVerified";
            if (!dp.failureReason.empty()) stage = "failed";
            direct = json{
                {"stage", stage},
                {"selected", dp.selected},
                {"bytesVerified", dp.bytesVerified},
                {"playing", dp.playing},
                {"selection", nullString(dp.selection)},
                {"itemId", nullString(dp.itemId)},
                {"editionId", nullString(dp.editionId)},
                {"representationId", nullString(dp.representationId)},
                {"byteLength", dp.byteLength > 0 ? json(dp.byteLength) : json(nullptr)},
                {"etagFingerprint", nullString(dp.etagFingerprint)},
                {"renewals", dp.renewals},
                {"grantGeneration", dp.grantGeneration},
                {"reasonCode", nullString(dp.reasonCode)},
                {"failureReason", nullText(dp.failureReason)},
                {"claim", dp.originalFileClaim && dp.playing ? json(dp.claim) : json(nullptr)},
            };
        }
        pj["directPlay"] = std::move(direct);
    }

    // Callback text and error text are untrusted: replace invalid UTF-8
    // instead of throwing on the frame thread.
    return pj.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

std::string playbackEvidenceWithNotice(const std::string& playerJson,
                                       const std::optional<NoticeEvidence>& notice) {
    json parsed = json::parse(playerJson, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object()) parsed = json::object();
    parsed["notice"] = noticeJson(notice);
    return parsed.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

void PlaybackEvidence::observe(const media::SessionSnapshot& snapshot,
                               const player::RoutePlan& route,
                               const player::PipelineStats& stats) {
    // Evidence is keyed on the application-allocated attempt id: an older
    // attempt never replaces newer evidence, and a retained terminal record
    // is only replaced by a newer attempt, never by the idle snapshot that
    // follows teardown.
    if (snapshot.attempt < snapshot_.attempt) return;
    if (frozen_ && snapshot.attempt <= snapshot_.attempt) return;
    snapshot_ = snapshot;
    route_ = route;
    stats_ = stats;
    frozen_ = snapshot.phase == media::SessionPhase::Terminal &&
              snapshot.cleanup != media::CleanupResult::Pending;
}

} // namespace platform
