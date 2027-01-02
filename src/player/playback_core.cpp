#include "player/playback_core.hpp"
#include "platform/crash_handler.hpp"

#include <algorithm>
#include <chrono>
#include <thread>
#include <utility>

namespace player {
namespace {

// Bound on the teardown that precedes a reload's Load. Long enough for the
// firmware's UNLOADCOMPLETED, short enough that a switch cannot hang the frame.
constexpr int kSwitchRetireTimeoutMs = 1500;

// A resume is observed only by a PLAYING callback that arrived after it: the
// adapter publishes the cumulative count of genuine PLAYING callbacks, and every
// callback from before the resume is already part of the baseline. An accepted
// Play is readiness, never transport observation.
bool freshTransportObserved(uint64_t baseline, const PipelineStats& now) {
    return now.playingCallbacks != baseline;
}

int64_t distanceTo(int64_t a, int64_t b) { return a > b ? a - b : b - a; }

// A presentation this far outside the route's duration is not a rounding
// difference or a last frame past the end: it is a different timeline.
constexpr int64_t kPresentationRangeSlackNs = 5LL * 1000 * 1000 * 1000;

// Whether a lane can take another packet at all. Each lane is drained against
// its own room, so neither a full audio horizon nor a full video queue can stop
// the other lane from being read (and from reaching the producer's EOF).
bool laneHasRoom(const PacketQueue& q) {
    return q.size() < q.limits().maxPackets && q.bytes() < q.limits().maxBytes;
}

int64_t steadyNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// One chooser row: the shared route builder decides support and the wire
// codec (profile-aware DTS naming, no route for an unknown codec, no route
// for a stream without channels/frequency).
AudioCandidate makeCandidate(const StreamInfo& stream) {
    const AudioRouteResult route = buildNativeAudioRoute(stream);
    AudioCandidate candidate;
    candidate.streamIndex = stream.index;
    candidate.codec = stream.codecName;
    candidate.wireCodec = route.route.wireCodec;
    candidate.supported = route.supported;
    candidate.channels = stream.channels;
    candidate.sampleRate = stream.sampleRate;
    candidate.role = stream.role;
    candidate.defaultTrack = stream.defaultTrack;
    return candidate;
}

bool programmeEligible(const StreamInfo& stream) {
    if (stream.role != StreamRole::Main || stream.commentary) return false;
    std::string label = stream.title;
    std::transform(label.begin(),label.end(),label.begin(),[](unsigned char c) { return std::tolower(c); });
    return label.find("commentary") == std::string::npos;
}

const char* firstCodecName(const std::vector<const StreamInfo*>& audios) {
    return audios.empty() ? "" : audios.front()->codecName.c_str();
}

} // namespace

const char* holdReasonName(HoldReason reason) {
    switch (reason) {
        case HoldReason::None: return "none";
        case HoldReason::InitialFill: return "initialFill";
        case HoldReason::Refilling: return "refilling";
        case HoldReason::Seeking: return "seeking";
        case HoldReason::Switching: return "switching";
    }
    return "none";
}

const char* terminalReasonName(TerminalReason reason) {
    switch (reason) {
        case TerminalReason::None: return "none";
        case TerminalReason::RefillTimeout: return "REFILL_TIMEOUT";
    }
    return "none";
}

RoutePlan planPlaybackRoute(const std::vector<StreamInfo>& streams, int64_t durationNs,
                            int chosenAudioStream) {
    RoutePlan plan;
    plan.durationNs = durationNs;

    const StreamInfo* video = nullptr;
    std::vector<const StreamInfo*> audios;
    for (const StreamInfo& s : streams) {
        if (s.kind == StreamKind::Video) {
            if (video) {
                // Feeding two video tracks into one elementary stream
                // reorders them.
                plan.disposition = RouteDisposition::Unsupported;
                plan.error = "multiple video tracks are not supported";
                return plan;
            }
            video = &s;
        } else if (s.kind == StreamKind::Audio) {
            audios.push_back(&s);
        }
    }
    if (!video) {
        plan.disposition = RouteDisposition::Unsupported;
        plan.error = "no video stream";
        return plan;
    }
    const StreamInfo& v = *video;
    plan.videoStreamIndex = v.index;
    plan.videoSourceCodec = v.codecName;
    plan.videoCodec = pipelineCodecName(v.codecName);
    plan.videoProfile = v.profile;
    plan.width = v.width;
    plan.height = v.height;
    plan.fpsRate = v.fpsRate;
    plan.fpsScale = v.fpsScale;
    if (plan.videoCodec.empty()) {
        plan.disposition = RouteDisposition::Unsupported;
        plan.error = "unsupported video codec: " + v.codecName;
        return plan;
    }
    // H.264/HEVC carry AVCC in the container and need Annex-B before Starfish;
    // the conversion itself belongs to the media producer.
    plan.needAnnexB = v.codecName == "h264" || v.codecName == "hevc";

    // HDR/DV metadata is part of the route: the adapter is told what the
    // picture is instead of inferring it, and no routing decision below is
    // allowed to discard it.
    plan.hdr.colorPrimaries = v.colorPrimaries;
    plan.hdr.colorTransfer = v.colorTransfer;
    plan.hdr.colorSpace = v.colorSpace;
    plan.hdr.colorRange = v.colorRange;
    plan.hdr.hasMasteringPrimaries = v.hasMasteringPrimaries;
    plan.hdr.hasMasteringLuminance = v.hasMasteringLuminance;
    for (int i = 0; i < 3; ++i) {
        plan.hdr.primX[i] = v.primX[i];
        plan.hdr.primY[i] = v.primY[i];
    }
    plan.hdr.whiteX = v.whiteX;
    plan.hdr.whiteY = v.whiteY;
    plan.hdr.minLuminanceX10000 = v.minLuminanceX10000;
    plan.hdr.maxLuminanceX10000 = v.maxLuminanceX10000;
    plan.hdr.hasContentLight = v.hasContentLight;
    plan.hdr.maxCLL = v.maxCLL;
    plan.hdr.maxFALL = v.maxFALL;

    // Dolby Vision must be routed deliberately or refused; never as plain
    // HEVC/AV1 with the metadata ignored.
    if (v.hasDovi) {
        const DoviRoute dv = classifyDovi(v.dovi, v.codecName, 1);
        if (dv == DoviRoute::None) {
            plan.disposition = RouteDisposition::Unsupported;
            plan.error = "ambiguous or unsupported Dolby Vision profile " +
                         std::to_string(v.dovi.profile);
            return plan;
        }
        plan.dolbyProfile = v.dovi.profile;
        // el_present_flag says an enhancement layer exists, not that it is a
        // separate track; one elementary stream is all this route can carry.
        plan.dolbyDualTrack = false;
        plan.hdr.dvCompatibilityId = v.dovi.blSignalCompatibilityId;
        plan.hdr.dvBlPresent = v.dovi.blPresent;
        plan.hdr.dvElPresent = v.dovi.elPresent;
        plan.hdr.dvRpuPresent = v.dovi.rpuPresent;
    } else if (v.doviRecordMalformed) {
        // The container declared Dolby Vision but the record could not be
        // parsed. Only the dvhe/dvh1 tag used to guard this, so another
        // container's malformed record silently played as plain HEVC/AV1.
        plan.disposition = RouteDisposition::Unsupported;
        plan.error = "malformed Dolby Vision record (declared without a usable configuration)";
        return plan;
    } else if (hasDolbyVisionTag(v.codecTag)) {
        // The tag alone is a DV declaration whose configuration was not
        // parsed (missing or malformed record): playing it as plain HEVC
        // would drop the DV signalling, and it is not the same file as one
        // that never declared DV at all.
        plan.disposition = RouteDisposition::Unsupported;
        plan.error = "Dolby Vision tag " + v.codecTag + " without a parsed DOVI record";
        return plan;
    }

    plan.hasAudioStreams = !audios.empty();
    if (audios.empty()) {
        if (chosenAudioStream >= 0) {
            plan.disposition = RouteDisposition::Unsupported;
            plan.error = "chosen audio track " + std::to_string(chosenAudioStream) +
                         " is not an audio stream of this file";
        }
        return plan;
    }

    for (const StreamInfo* a : audios) plan.audioCandidates.push_back(makeCandidate(*a));

    if (chosenAudioStream >= 0) {
        const StreamInfo* chosen = nullptr;
        for (const StreamInfo* a : audios)
            if (a->index == chosenAudioStream) chosen = a;
        if (!chosen) {
            plan.disposition = RouteDisposition::Unsupported;
            plan.error = "chosen audio track " + std::to_string(chosenAudioStream) +
                         " is not an audio stream of this file";
            return plan;
        }
        const AudioRouteResult route = buildNativeAudioRoute(*chosen);
        if (!route.supported) {
            plan.disposition = RouteDisposition::Unsupported;
            plan.error = "chosen audio track " + std::to_string(chosen->index) +
                         " has no route: " + route.reason;
            return plan;
        }
        plan.audio = route.route;
        return plan;
    }

    // Programme eligibility comes before fidelity ranking: a commentary or
    // accessibility track is never the programme an automatic selection
    // falls back to, however well it ranks.
    const StreamInfo* preferred = nullptr; // highest-priority programme track
    int bestPriority = -1;
    for (const StreamInfo* a : audios) {
        if (!programmeEligible(*a)) continue;
        const int priority = audioStreamPriority(*a);
        // The container's DEFAULT disposition names the intended programme, so
        // it breaks a rank tie; it never outranks a higher-fidelity track.
        const bool defaultTieBreak =
            priority == bestPriority && a->defaultTrack && preferred && !preferred->defaultTrack;
        if (priority > bestPriority || defaultTieBreak) {
            bestPriority = priority;
            preferred = a;
        }
    }
    const auto alternativeSupported = [&plan, preferred](bool includeCommentary) {
        return std::any_of(plan.audioCandidates.begin(), plan.audioCandidates.end(),
                           [preferred, includeCommentary](const AudioCandidate& c) {
                               if (!c.supported) return false;
                               if (preferred && c.streamIndex == preferred->index) return false;
                               // A flagged track can only be chosen explicitly.
                               if (!includeCommentary && c.role != StreamRole::Main) return false;
                               return true;
                           });
    };

    if (!preferred) {
        // No programme track at all: nothing may be selected automatically.
        if (alternativeSupported(true)) {
            plan.disposition = RouteDisposition::AudioChoiceRequired;
            plan.error = "audio track choice required: file has no programme audio track";
        } else {
            plan.disposition = RouteDisposition::Unsupported;
            plan.error = "unsupported audio track: " + std::string(firstCodecName(audios));
        }
        return plan;
    }
    const AudioRouteResult preferredRoute = buildNativeAudioRoute(*preferred);
    if (preferredRoute.supported) {
        plan.audio = preferredRoute.route;
        return plan;
    }
    // The preferred programme track has no route; an automatic substitution
    // would be a fidelity decision, so the viewer chooses.
    const std::string refusal =
        ": " + (preferredRoute.reason.empty() ? preferred->codecName : preferredRoute.reason);
    if (alternativeSupported(true)) {
        plan.disposition = RouteDisposition::AudioChoiceRequired;
        plan.error = "audio track choice required: " + preferred->codecName + refusal;
    } else {
        plan.disposition = RouteDisposition::Unsupported;
        plan.error = "unsupported audio track: " + preferred->codecName + refusal;
    }
    return plan;
}

RoutePlan planPlaybackRoute(const Demuxer& demux, int chosenAudioStream) {
    return planPlaybackRoute(demux.streams(), demux.durationNs(), chosenAudioStream);
}

bool eosCompletionProven(const PipelineStats& stats, uint64_t requestId,
                         uint64_t generation) {
    return requestId > 0 && stats.generation == generation && stats.eosSettled &&
           stats.eosSettledGeneration == generation && stats.eosSettledRequest == requestId &&
           stats.eosRequested == requestId && stats.eosCompleted == requestId &&
           stats.eosPending == 0;
}

bool waitMediaClosed(MediaIo& io, AttemptKey key, std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (;;) {
        while (auto event = io.pollControl())
            if (event->key == key && event->kind == IoEvent::Kind::Closed) return true;
        if (std::chrono::steady_clock::now() >= deadline) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

PlaybackCore::PlaybackCore(MediaIo& io, AttemptKey key, std::shared_ptr<const OpenedMedia> media,
                           PipelineAdapter& pipe, CoreConfig cfg)
    : io_(io),
      key_(key),
      inventory_(std::move(media)),
      pipe_(pipe),
      cfg_(cfg),
      sched_(cfg.feed),
      videoQ_(cfg.videoLimits),
      audioQ_(cfg.audioLimits),
      queuedKey_(key) {
    if (!cfg_.clockNs) cfg_.clockNs = steadyNs;
}

int64_t PlaybackCore::nowNs() const { return cfg_.clockNs(); }

bool PlaybackCore::transportObserved(const PipelineStats& st) const {
    return resumePending_ ? freshTransportObserved(resumeTransportBase_, st) : st.playingObserved;
}

bool PlaybackCore::presentationInFile(int64_t presentationNs) const {
    // An unknown duration cannot bound anything; it is not an invented range.
    if (elapsedInFileRange(presentationNs, route_.durationNs, kPresentationRangeSlackNs))
        return true;
    // The target this attempt asked the producer to position at is this
    // attempt's own timeline even when the container's declared duration is
    // short or wrong: the caller asked for that instant, and the landing
    // tolerance is what qualifies it.
    const int64_t tol = presentationNs <= landingTargetNs_
                            ? cfg_.landingBackToleranceNs
                            : cfg_.landingToleranceNs;
    return landingTargetNs_ >= 0 && distanceTo(presentationNs, landingTargetNs_) <= tol;
}

void PlaybackCore::fail(const std::string& why) {
    platform::crash::logError("playback_core_fail", why);
    endHold();
    snap_.state = CoreState::Failed;
    if (snap_.error.empty()) snap_.error = why;
}

void PlaybackCore::armLanding(int64_t targetNs) {
    const PipelineStats st = pipe_.stats();
    landingFrameBase_ = st.frameReady;
    // The fence is the segment the setup produced, not the pre-flush one.
    landingGeneration_ = st.generation;
    // The pre-seek sample is the baseline a landing must have moved away from.
    // Re-arming the same target (the producer acknowledging the setup) keeps
    // it: the flush already dropped the pipeline's published sample.
    if (!awaitingLanding_ || landingTargetNs_ != targetNs) {
        landingBaselineValid_ = havePresentation_;
        landingBaselineNs_ = lastPresentationNs_;
    }
    landingTargetNs_ = targetNs;
    landingArmedActiveNs_ = activeNs_;
    awaitingLanding_ = true;
    snap_.seekPending = true;
    snap_.hasLanding = false;
    snap_.hasVerifiedPosition = false;
    snap_.firstFrameSeen = false;
    havePresentation_ = false;
    regressing_ = false;
}

bool PlaybackCore::start(const StartSpec& spec, std::string& error) {
    if (snap_.state != CoreState::Idle) {
        error = "session already started";
        fail(error);
        return false;
    }
    if (!inventory_) {
        error = "no media inventory was published for this attempt";
        fail(error);
        return false;
    }
    route_ = planPlaybackRoute(inventory_->streams, inventory_->durationNs, spec.audioStreamIndex);
    if (!route_.playable()) {
        error = route_.error.empty() ? "route is not playable" : route_.error;
        fail(error);
        return false;
    }
    // Nothing has been selected by hand yet: the track the attempt started with
    // is what the pipeline decodes.
    audioSel_.activeIndex = route_.audio.streamIndex;
    snap_.requestedStartNs = spec.startNs;
    windowId_ = spec.windowId;

    // Stream selection and the resume position are the producer's work: this
    // only admits them, and every outcome (Prepared/Failed) comes back as
    // evidence. The producer filters by selection and converts to Annex-B.
    IoSelection selection;
    selection.video = route_.videoStreamIndex;
    selection.audio = route_.audio.streamIndex;
    selection.subtitle = -1;
    selection.startNs = spec.startNs;
    selection.transcodeAudioToAc3 = route_.audio.softwareOutput;
    if (!io_.prepare(key_, selection)) {
        error = "media prepare was refused for this attempt";
        fail(error);
        return false;
    }

    LoadSpec load = loadSpecFor(route_.audio, spec.startNs);
    // HDR signalling is a route precondition and travels WITH the Load, so the
    // pipeline declares the picture before it can report LOADCOMPLETED. A
    // declaration submitted after Load could lose the race with an inline
    // completion, letting the first Play start an undeclared picture.
    const std::string hdrPayload = load.hdrInfoJson;
    snap_.hdr.sourceMetadata = hdrMetadataObserved(route_.hdr);
    snap_.hdr.declarationSubmitted = !hdrPayload.empty();
    std::string loadError;
    loadErrorBase_ = pipe_.stats().errors;
    if (!pipe_.load(load, loadError)) {
        error = "pipeline load failed: " + loadError;
        fail(error);
        return false;
    }
    // The declaration travelled with the Load; from here on only the adapter's
    // explicit state can say it was accepted. A refusal this early means the
    // attempt cannot deliver the picture it declared, so nothing is fed.
    if (snap_.hdr.declarationSubmitted) {
        const HdrSignalling signal = pipe_.stats().hdrState;
        if (hdrSignallingFailed(signal)) {
            error = "HDR signalling failed: the pipeline refused the declaration";
            snap_.hdr.declarationAccepted = false;
            fail(error);
            return false;
        }
        snap_.hdr.declarationAccepted =
            signal == HdrSignalling::Accepted ? std::optional<bool>(true) : std::nullopt;
    }
    const PipelineStats afterLoad = pipe_.stats();
    snap_.segment = afterLoad.generation;
    // The resume fence is armed after Load: the loaded pipeline is the
    // segment the presentation must come from. The gate stays closed until the
    // producer acknowledges the setup (Prepared), so a pre-setup sample is
    // never landing evidence.
    if (spec.startNs > 0) {
        setupTargetNs_ = spec.startNs;
        armLanding(spec.startNs);
        sched_.onSeek();
    }
    snap_.state = CoreState::Loading;
    stageStartNs_ = nowNs();
    lastProgressNs_ = stageStartNs_;
    lastTickNs_ = stageStartNs_;
    // Playback is not running yet: the initial fill is what holds it until
    // playback is observed (or the loading deadline names the failure).
    cushionEstablished_ = false;
    enterHold(HoldReason::InitialFill, stageStartNs_);
    return true;
}

bool PlaybackCore::pushPacket(Packet&& pkt) {
    PacketQueue& q = pkt.kind == StreamKind::Audio ? audioQ_ : videoQ_;
    if (q.push(std::move(pkt)) == PushResult::Ok) return true;
    return false;
}

const AudioRoute& PlaybackCore::feedAudioRoute() const {
    return audioSwitch_.active ? audioSwitch_.targetAudio : route_.audio;
}

void PlaybackCore::fenceQueuedMedia() {
    if (queuedKey_ == key_) return;
    snap_.stale += videoQ_.size() + audioQ_.size() + (pending_ ? 1u : 0u);
    videoQ_.clear();
    audioQ_.clear();
    pending_.reset();
    queuedKey_ = key_;
}

bool PlaybackCore::feedReady(const PipelineStats& st) const {
    // A9 exposes this as PipelineStats::feedReady. Until it lands, the same
    // fact is the adapter's per-segment readiness latch: accepted Play admits
    // media, independently of the PLAYING callback.
    return st.loaded && st.playAccepted && st.playing;
}

bool PlaybackCore::mayPump(const PipelineStats& st) const {
    const bool eligiblePhase =
        snap_.state == CoreState::Loading || snap_.state == CoreState::Playing;
    return eligiblePhase && st.generation == snap_.segment && feedReady(st) &&
           producerSetupAcknowledged_ && !st.startupFailed &&
           !hdrSignallingBlocks(st.hdrState) && !hdrSignallingFailed(st.hdrState);
}

bool PlaybackCore::drainFromIo() {
    const AudioRoute& audio = feedAudioRoute();
    // EndOfInput may arrive while its packets are still in the handoff, so
    // the loop is bounded by work, not by the event (the watermark below
    // decides when the segment is really drained). The queues are the bound:
    // reading ahead into them is what lets the producer reach its own end.
    for (int i = 0; i < cfg_.maxReadsPerTick; ++i) {
        // A retained packet must be placed before its lane takes anything new,
        // or the producer advances past it and the packet is lost.
        if (pending_) {
            Packet retry = *pending_;
            if (pushPacket(std::move(retry))) pending_.reset();
        }
        // Video first, then audio, each only while its own lane has room: a
        // full or compressed lane stops itself, never the other one.
        std::optional<IoPacket> next;
        if ((!pending_ || pending_->kind != StreamKind::Video) && laneHasRoom(videoQ_))
            next = io_.pollPacket(StreamKind::Video);
        if (!next && (!pending_ || pending_->kind != StreamKind::Audio) && laneHasRoom(audioQ_))
            next = io_.pollPacket(StreamKind::Audio);
        if (!next) break;
        if (next->key != key_) {
            // Evidence from an attempt this core does not own is not media.
            ++snap_.stale;
            continue;
        }
        Packet pkt = std::move(next->packet);
        if (pkt.seq > lastSeq_) lastSeq_ = pkt.seq;

        const bool wanted =
            (pkt.kind == StreamKind::Video && pkt.streamIndex == route_.videoStreamIndex) ||
            (pkt.kind == StreamKind::Audio && audio.attached() &&
             pkt.streamIndex == audio.streamIndex);
        if (!wanted) {
            ++snap_.skipped; // other tracks, data: never submitted
            continue;
        }
        // Annex-B framing grows a packet, and the producer already converted
        // it: the capacity check belongs on the bytes that will be queued.
        PacketQueue& q = pkt.kind == StreamKind::Audio ? audioQ_ : videoQ_;
        const size_t capacity = std::min(cfg_.maxPacketBytes, q.limits().maxBytes);
        if (pkt.size() > capacity) {
            fail("packet of " + std::to_string(pkt.size()) +
                 " bytes exceeds the destination queue capacity (" +
                 std::to_string(capacity) + " bytes)");
            return false;
        }
        Packet queued = pkt;
        if (!pushPacket(std::move(queued))) {
            pending_ = std::move(pkt); // retained verbatim, retried next tick
            break;
        }
    }
    return snap_.state != CoreState::Failed;
}

void PlaybackCore::serviceIo() {
    if (snap_.state == CoreState::Failed || snap_.state == CoreState::Done) return;
    while (auto event = io_.pollControl()) {
        if (event->key != key_) {
            // Evidence from an attempt this core does not own (a switch posts
            // one identity-advancing command at a time, so its own
            // acknowledgements always carry the current identity).
            ++snap_.stale;
            continue;
        }
        switch (event->kind) {
            case IoEvent::Kind::Opened:
                // The probe inventory was consumed before this attempt started;
                // a second one is not something this layer acts on.
                break;
            case IoEvent::Kind::SelectCompleted:
                // The producer applied the selection the reload posted. That is
                // not proof of a switch: the evidence this transaction requires
                // is the preparation acknowledgement plus target audio near the
                // captured position and a fresh landing.
                break;
            case IoEvent::Kind::Prepared:
            case IoEvent::Kind::SeekCompleted: {
                // The producer reached the new segment's first packet. Only now
                // is a presentation evidence about this segment.
                const bool prepared = audioSwitch_.active &&
                                      event->key == audioSwitch_.prepareKey;
                if (prepared) {
                    // The preparation this switch posted is acknowledged: the
                    // acknowledgement of any other identity is not this
                    // transaction's evidence.
                    audioSwitch_.prepareAcked = true;
                }
                if (setupTargetNs_ >= 0) {
                    // A switch resumes at its captured position: the landing it
                    // owes is measured from there, in the new generation.
                    armLanding(setupTargetNs_);
                }
                producerSetupAcknowledged_ = true;
                break;
            }
            case IoEvent::Kind::EndOfInput:
                eofSeen_ = true;
                eofWatermark_ = event->lastSequence;
                break;
            case IoEvent::Kind::Failed:
                // A failure while a switch is in flight is not terminal yet: the
                // previous route still has its one restoration.
                audioSwitchFailure(event->error.empty() ? "media I/O failed"
                                                        : "media I/O failed: " + event->error);
                break;
            case IoEvent::Kind::Cancelled:
                // Cancellation is an explicit outcome, never a natural end.
                snap_.cancelled = true;
                fail("media I/O cancelled");
                break;
            case IoEvent::Kind::Closed:
                fail("media I/O closed before the attempt finished");
                break;
        }
    }
}

void PlaybackCore::feedQueues(int64_t nowNs) {
    const FeedPumpResult r = sched_.pump(
        nowNs, videoQ_, audioQ_,
        [this](FeedChoice, const Packet& p) -> FeedOutcome {
            FeedOutcome out;
            const int64_t beganNs = cfg_.clockNs();
            const bool belongs =
                (p.kind == StreamKind::Video && p.streamIndex == route_.videoStreamIndex) ||
                (p.kind == StreamKind::Audio && packetBelongsToAudioRoute(feedAudioRoute(), p));
            if (!belongs) {
                // Reaching the adapter outside the declared route is a bug in
                // this layer, not a pipeline refusal.
                fail("route invariant: submitted stream " + std::to_string(p.streamIndex) +
                     " is not part of the active route");
                out.attempt = FeedAttempt::Failed;
            } else {
                const FeedResult res = pipe_.feed(p);
                if (res == FeedResult::Ok) {
                    out.attempt = FeedAttempt::Accepted;
                    if (p.kind == StreamKind::Video) {
                        ++snap_.fedVideo;
                        // The picture evidence this tail is judged against: the
                        // newest video timestamp the pipeline was actually given.
                        if (p.hasPts) {
                            hasFedVideoPts_ = true;
                            lastFedVideoPtsNs_ = p.ptsNs;
                        }
                    } else {
                        ++snap_.fedAudio;
                        // Accepted target audio with a timestamp near the
                        // captured position is the feed-side half of a switch's
                        // proof; an untimestamped packet proves nothing about
                        // where the target track has data.
                        if (audioSwitch_.active && p.streamIndex == audioSwitch_.target &&
                            (p.hasPts || p.hasDts))
                            audioSwitch_.window.onAccepted(p.feedPtsNs());
                        // The picture is final: music that keeps arriving is
                        // progress, and the watchdog still fails a tail that
                        // stops arriving.
                        if (audioTail_) tailProgressed_ = true;
                    }
                } else if (res == FeedResult::BufferFull) {
                    out.attempt = FeedAttempt::Refused;
                    ++snap_.refused;
                } else {
                    // Settle outside the pump so a reload cannot invalidate its head.
                    out.attempt = FeedAttempt::Failed;
                }
            }
            // Transport acceptance is pacing information only: it never
            // counts as playback progress.
            out.elapsedNs = cfg_.clockNs() - beganNs;
            return out;
        });
    if (r.failed) {
        if (snap_.state != CoreState::Failed) audioSwitchFailure("pipeline refused a packet");
    }
}

void PlaybackCore::enterDraining(int64_t nowNs) {
    if (eosSent_) return;
    // Never end a segment whose seek has not landed: an early EOS suppresses
    // the tail permanently.
    if (awaitingLanding_) return;
    endHold();
    const PipelineStats before = pipe_.stats();
    eosGeneration_ = before.generation;
    if (!pipe_.pushEos()) {
        fail("EOS submission failed");
        return;
    }
    const PipelineStats after = pipe_.stats();
    eosRequestId_ = after.eosRequested;
    if (eosRequestId_ == 0 || eosRequestId_ == before.eosRequested) {
        // The adapter reserved no request, so no callback can be attributed
        // to this EOS.
        fail("EOS request was not reserved");
        return;
    }
    eosSent_ = true;
    snap_.eosRequested = true;
    snap_.state = CoreState::Draining;
    stageStartNs_ = nowNs;
}

void PlaybackCore::serviceLifecycle(int64_t nowNs) {
    const PipelineStats st = pipe_.stats();

    // A deferred signalling failure is visible in this attempt, not just as a
    // string: the firmware refused the HDR declaration the route requires, so
    // nothing may be fed or played.
    if (hdrSignallingFailed(st.hdrState)) {
        fail("HDR signalling failed: " +
             (st.lastError.empty() ? std::string("pipeline refusal") : st.lastError));
        return;
    }
    if (st.hdrState == HdrSignalling::Accepted) snap_.hdr.declarationAccepted = true;

    // Failure precedence is global: a decoder/pipeline error is terminal in
    // every phase (Loading, Playing, Paused, Draining). Completion can never
    // outrun an observed error, so an error during drain is not a natural end.
    // A switch in flight owns its own failure handling: the previous route still
    // has its one restoration before the attempt is written off.
    if (st.startupFailed) {
        audioSwitchFailure("pipeline rejected playback start" +
                           (st.lastError.empty() ? std::string() : ": " + st.lastError));
        return;
    }
    if (st.errors > loadErrorBase_ && !st.lastError.empty()) {
        audioSwitchFailure("pipeline error: " + st.lastError);
        return;
    }

    // Callback activity and presentation advancement are independent
    // evidence: frames arriving is not media time moving.
    if (st.frameReady != lastFrameReady_) {
        lastFrameReady_ = st.frameReady;
        lastFrameCallbackNs_ = nowNs;
        lastProgressNs_ = nowNs;
        if (st.frameReady > 0) {
            snap_.firstFrameSeen = true;
            // Decoding is its own observation: a frame arrived. It says
            // nothing about the metadata having been retained or accepted, and
            // nothing about the panel's mode.
            snap_.hdr.decodingObserved = true;
        }
    }
    if (st.hasPresentationPts) {
        if (!havePresentation_ || st.presentationPtsNs > lastPresentationNs_) {
            havePresentation_ = true;
            lastPresentationNs_ = st.presentationPtsNs;
            lastPresentationAdvanceNs_ = nowNs;
            lastProgressNs_ = nowNs;
            regressing_ = false;
            const bool inFile = presentationInFile(st.presentationPtsNs);
            if (!inFile) ++snap_.presentationOutOfFile;
            if (!awaitingLanding_ && snap_.state != CoreState::Loading && inFile &&
                transportObserved(st) && st.generation == snap_.segment) {
                snap_.hasVerifiedPosition = true;
                snap_.verifiedPositionNs = st.presentationPtsNs;
            }
        } else if (st.presentationPtsNs < lastPresentationNs_) {
            if (!regressing_) {
                regressing_ = true;
                regressionStartNs_ = nowNs;
            }
        } else {
            regressing_ = false;
        }
        sched_.onPresentation(st.presentationPtsNs);
        snap_.hasPresentation = true;
        snap_.presentationNs = st.presentationPtsNs;
    }

    // A seek lands only on a presentation from the segment its setup created,
    // only after the producer acknowledged that setup, and only within the
    // target tolerance: a newer frame count alone (or the old segment's
    // sample) is not a landing.
    if (awaitingLanding_ && producerSetupAcknowledged_ && st.hasPresentationPts &&
        st.generation == landingGeneration_ && st.frameReady > landingFrameBase_ &&
        snap_.state != CoreState::Paused) {
        const int64_t delta = st.presentationPtsNs - landingTargetNs_;
        // The sample must be nearer the requested target than the pre-seek
        // sample was: a sample that did not move is the old position, not the
        // new segment. A seek to the position the pre-seek sample already had
        // is refused earlier as a no-op (seek), so a repeat can never need
        // equality here.
        const bool moved =
            !landingBaselineValid_ ||
            (landingBaselineNs_ < landingTargetNs_ && delta >= 0 && delta <= 100'000'000) ||
            distanceTo(st.presentationPtsNs, landingTargetNs_) <
                distanceTo(landingBaselineNs_, landingTargetNs_);
        if (moved && delta <= cfg_.landingToleranceNs && delta >= -cfg_.landingBackToleranceNs &&
            presentationInFile(st.presentationPtsNs)) {
            awaitingLanding_ = false;
            snap_.hasLanding = true;
            snap_.landingNs = st.presentationPtsNs;
            snap_.landingTargetNs = landingTargetNs_;
            snap_.firstFrameSeen = true;
            lastProgressNs_ = nowNs;
            regressing_ = false;
            // The landing is an observation; becoming a PERSISTABLE position is a
            // separate fact. A preroll frame is a picture, not proof that the
            // transport resumed, so only a landing reached with the attempt's own
            // PLAYING evidence can feed a checkpoint or a retirement.
            snap_.hasVerifiedPosition = transportObserved(st);
            if (snap_.hasVerifiedPosition) snap_.verifiedPositionNs = st.presentationPtsNs;
        }
    }
    snap_.seekPending = awaitingLanding_;
    // Resume evidence is published as observed: the count the resume baselined
    // before its Play, and whether it is still waiting for a later callback.
    snap_.resumePending = resumePending_;
    snap_.resumeCallbackBase = resumeTransportBase_;

    switch (snap_.state) {
        case CoreState::Loading: {
            // Load and Starting have separate budgets: a slow load must not
            // spend the transport budget, and readiness is never inferred.
            if (st.loaded && !snap_.loadCompleted) {
                snap_.loadCompleted = true;
                startingStartNs_ = nowNs;
            }
            snap_.playAccepted = st.playAccepted;
            snap_.playingObserved = st.playingObserved;
            // Startup needs a genuine PLAYING observation for this segment. A
            // resume needs one that arrived after it: the pre-pause callback is
            // not evidence about the resumed transport.
            const bool transport = transportObserved(st);
            // Only facts of this segment can start playback: a stale
            // generation must not bootstrap a Playing phase.
            if (st.loaded && st.playAccepted && transport && st.generation == snap_.segment) {
                resumePending_ = false;
                snap_.resumePending = false; // the same tick that resolved it
                snap_.state = CoreState::Playing;
                // A presentation observed during preroll belongs to this
                // segment, and transport is now observed: it is checkpoint
                // eligible until a pending landing says otherwise.
                if (!awaitingLanding_ && havePresentation_ &&
                    presentationInFile(lastPresentationNs_)) {
                    snap_.hasVerifiedPosition = true;
                    snap_.verifiedPositionNs = lastPresentationNs_;
                }
                stageStartNs_ = nowNs;
                lastProgressNs_ = nowNs;
                lastPresentationAdvanceNs_ = nowNs;
                firstFrameDeadlineNs_ = nowNs + cfg_.firstFrameTimeoutNs;
                return;
            }
            if (!st.loaded) {
                if (nowNs - stageStartNs_ > cfg_.loadTimeoutNs)
                    fail("pipeline load timed out (no LOADCOMPLETED)");
            } else if (nowNs - startingStartNs_ > cfg_.startingTimeoutNs) {
                fail(resumePending_ ? "pipeline never observed playing after resume"
                     : st.playAccepted ? "pipeline never observed playing after Play"
                                       : "pipeline never accepted Play");
            }
            return;
        }
        case CoreState::Playing: {
            // A pending switch blocks feeding while it waits for the producer, so
            // the stall and landing watchdogs must not end the attempt for a
            // transition this layer asked for: the switch has its own budget.
            if (audioSwitch_.active) return;
            if (awaitingLanding_) {
                if (activeNs_ - landingArmedActiveNs_ > cfg_.landingTimeoutNs) {
                    const std::string obs =
                        st.hasPresentationPts
                            ? ("last=" +
                               std::to_string((st.presentationPtsNs - landingTargetNs_) /
                                              1000000) +
                               "ms gen=" + std::to_string(st.generation) + "/" +
                               std::to_string(landingGeneration_))
                            : "last=none";
                    fail("seek did not land: no presentation within -" +
                         std::to_string(cfg_.landingBackToleranceNs / 1000000) + "/+" +
                         std::to_string(cfg_.landingToleranceNs / 1000000) +
                         " ms of the target from the new segment (" + obs +
                         " ack=" + (producerSetupAcknowledged_ ? "1" : "0") + ")");
                }
                return;
            }
            // A cushion hold owns its own wall-clock budget: the stall and
            // no-frame watchdogs must not fire because this layer paused the
            // picture to refill it.
            if (holdReason_ == HoldReason::Refilling || holdReason_ == HoldReason::Seeking)
                return;
            if (!snap_.firstFrameSeen) {
                // Absolute: accepted packets can never defer it.
                if (nowNs >= firstFrameDeadlineNs_) fail("no first frame");
                return;
            }
            if (audioTail_) {
                // The picture is final and the music is still arriving: only
                // the tail can progress, and a tail that stops arriving is
                // still a stall. A picture that ran dry before the producer
                // reached its end is named as that, never as a finished tail.
                if (nowNs - lastProgressNs_ > cfg_.stallTimeoutNs)
                    fail(eofSeen_ ? "audio tail stalled after the last video frame"
                                  : "picture exhausted and no further media arrived before "
                                    "the producer reached its end");
                return;
            }
            // Legitimate stops are phase changes (pause, drain, seek); here
            // playback is active and evidence must keep arriving.
            if (st.hasPresentationPts && regressing_ &&
                nowNs - regressionStartNs_ > cfg_.presentationStallTimeoutNs) {
                fail("media time regressed: presentation PTS went backwards and stopped "
                     "advancing");
                return;
            }
            if (st.hasPresentationPts && !regressing_ &&
                nowNs - lastPresentationAdvanceNs_ > cfg_.presentationStallTimeoutNs) {
                const bool callbacksContinue = nowNs - lastFrameCallbackNs_ <= cfg_.stallTimeoutNs;
                fail(callbacksContinue
                         ? "media time frozen: frame callbacks continue but presentation PTS "
                           "has not advanced"
                         : "playback stalled (no fresh frame or presentation)");
                return;
            }
            // No media time to judge, or it is moving: the plain no-progress
            // deadline still applies (frame callbacks and presentation both).
            if (nowNs - lastProgressNs_ > cfg_.stallTimeoutNs)
                fail("playback stalled (no fresh frame or presentation)");
            return;
        }
        case CoreState::Paused:
            return;
        case CoreState::Draining: {
            if (eosCompletionProven(st, eosRequestId_, eosGeneration_)) {
                // Completion needs a frame that was actually observed.
                if (!snap_.firstFrameSeen) {
                    fail("end of stream settled with no frame observed");
                    return;
                }
                snap_.state = CoreState::Done;
                return;
            }
            if (nowNs - stageStartNs_ > cfg_.drainTimeoutNs) {
                fail("pipeline did not settle end of stream");
            }
            return;
        }
        default:
            return;
    }
}

void PlaybackCore::pumpMedia(int64_t nowNs) {
    // The key fence runs before anything is admitted or fed: media of a key an
    // audio switch, seek or reprime superseded can never reach a new route.
    fenceQueuedMedia();
    // Preroll is fed from Loading too: accepted Play admits bounded decoder
    // input, while the PLAYING callback stays an independent observation.
    const PipelineStats st = pipe_.stats();
    if (holdPausedFirmware_) {
        // Held on the cushion: keep pulling the producer into the queues (the
        // reader stays alive so the cushion can actually refill) but submit
        // nothing to the transport this layer paused.
        drainFromIo();
        return;
    }
    if (!mayPump(st)) return;

    if (!drainFromIo()) return;
    // The last picture is not always the end of the media. Once no video packet
    // is left to submit (queued or retained) and the picture presented
    // everything it was given, this attempt holds no further picture: the video
    // stream cannot produce again. EndOfInput is deliberately not required here,
    // because the producer only publishes it after reading the whole source, and
    // a long audio tail cannot be read while the picture clock that paced the
    // feed has stopped. A mid-film freeze is still caught: while more video is
    // queued or has not been presented yet, this is false and the stall
    // watchdog names the picture instead.
    audioTail_ = videoQ_.empty() && (!pending_ || pending_->kind == StreamKind::Audio) &&
                 havePresentation_ &&
                 (!hasFedVideoPts_ || lastPresentationNs_ >= lastFedVideoPtsNs_);
    // Pace decoder preroll from the requested time. A distant preceding
    // keyframe must not exhaust the feed horizon before the target picture.
    // This scheduler clock never supplies presentation evidence.
    if (awaitingLanding_ && landingTargetNs_ > 0)
        sched_.onPresentation(landingTargetNs_);
    sched_.setAudioTail(audioTail_);
    feedQueues(nowNs);
    if (tailProgressed_) {
        tailProgressed_ = false;
        lastProgressNs_ = nowNs;
        lastPresentationAdvanceNs_ = nowNs;
    }

    // End of application work: every packet the producer pushed before EOF is
    // consumed (its watermark), the tail is handed to the pipeline, and the
    // settling callback declares completion. A watermark that has not been
    // reached yet is not a reason to finish early. Only an observed transport
    // may drain: an EOF during preroll cannot bypass the startup deadline.
    if (snap_.state == CoreState::Playing && eofSeen_ && lastSeq_ >= eofWatermark_ &&
        !pending_ && videoQ_.empty() && audioQ_.empty()) {
        enterDraining(nowNs);
    }
    snap_.nextWakeDelayNs = sched_.nextWakeDelayNs(nowNs, videoQ_, audioQ_);
}

size_t PlaybackCore::videoLowWaterBytes() const {
    const size_t target = videoQ_.limits().targetBytes;
    return target == 0 ? 0 : std::max<size_t>(1, target / 8);
}

bool PlaybackCore::observedProgressSince(const PipelineStats& st) const {
    // Recovery is a current-generation transport observation plus an advancing
    // presentation that crosses the resume watermark. A frame-ready counter, a
    // stale segment's sample or a playback callback from before the resume Play
    // alone never finishes the episode.
    if (st.generation != snap_.segment) return false;
    if (!st.playingObserved) return false;
    if (st.playingCallbacks == holdProgressPlayingBase_) return false;
    if (!st.hasPresentationPts) return false;
    if (!holdProgressHadPts_) return true;
    return st.presentationPtsNs > holdProgressPtsBase_;
}

void PlaybackCore::enterHold(HoldReason reason, int64_t nowNs) {
    if (reason == HoldReason::None) {
        endHold();
        return;
    }
    if (holdReason_ == reason) return;
    if (holdReason_ == HoldReason::None) ++snap_.holdCount;
    holdReason_ = reason;
    holdSinceNs_ = nowNs;
    snap_.holdReason = reason;
    snap_.holdSinceNs = nowNs;
    if (reason == HoldReason::Refilling) {
        platform::crash::breadcrumb("core:refill-enter");
        // One watermark and deadline per involuntary episode. A later resume
        // Play or renewed data never moves either: recovery must cross this
        // mark on a current-generation transport observation.
        holdResumeWatermarkValid_ = snap_.hasPresentation || havePresentation_;
        holdResumeWatermarkNs_ =
            snap_.hasPresentation ? snap_.presentationNs : lastPresentationNs_;
        holdProgressHadPts_ = holdResumeWatermarkValid_;
        holdProgressPtsBase_ = holdResumeWatermarkNs_;
    } else {
        // A different hold episode (seek/switch/initial fill) never inherits a
        // refill watermark.
        holdResumeWatermarkValid_ = false;
        holdResumeWatermarkNs_ = 0;
    }
}

void PlaybackCore::endHold() {
    holdReason_ = HoldReason::None;
    holdSinceNs_ = 0;
    holdPausedFirmware_ = false;
    holdAwaitingProgress_ = false;
    holdGoalBaseBytes_ = 0;
    holdProgressHadPts_ = false;
    holdProgressPtsBase_ = 0;
    holdProgressPlayingBase_ = 0;
    holdResumeWatermarkNs_ = 0;
    holdResumeWatermarkValid_ = false;
    snap_.holdReason = HoldReason::None;
    snap_.holdSinceNs = 0;
}

void PlaybackCore::holdTimedOut() {
    platform::crash::breadcrumb("core:refill-timeout");
    const HoldReason reason = holdReason_;
    const std::string ms = std::to_string(cfg_.holdBudgetNs / 1000000);
    endHold();
    if (reason == HoldReason::Refilling)
        snap_.terminalReason = TerminalReason::RefillTimeout;
    fail("buffering timed out: video cushion was not refilled within " + ms + " ms");
}

void PlaybackCore::resumeFromHold(int64_t nowNs) {
    platform::crash::breadcrumb("core:refill-resume");
    (void)nowNs;
    const PipelineStats before = pipe_.stats();
    holdProgressFrameBase_ = before.frameReady;
    holdProgressPlayingBase_ = before.playingCallbacks;
    bool haveBasePts = before.hasPresentationPts;
    int64_t basePts = haveBasePts ? before.presentationPtsNs : 0;
    if (holdResumeWatermarkValid_ &&
        (!haveBasePts || holdResumeWatermarkNs_ > basePts)) {
        haveBasePts = true;
        basePts = holdResumeWatermarkNs_;
    }
    holdProgressHadPts_ = haveBasePts;
    holdProgressPtsBase_ = basePts;
    if (!pipe_.play()) {
        endHold();
        fail("pipeline refused to resume after buffering");
        return;
    }
    holdPausedFirmware_ = false;
    holdAwaitingProgress_ = true;
}

// The decoder's own cushion, in milliseconds: how far the elementary data we
// have delivered runs ahead of the picture the panel is showing. This is the
// quantity the firmware itself runs out of - our packet queue never fills,
// because feeding is gated by what the pipeline accepts, so queue bytes can
// never be the early-warning signal on a real attempt.
static bool firmwareLeadMs(const player::PipelineStats& st, int64_t& outMs) {
    if (!st.hasLastFedVideoPts || !st.hasPresentationPts) return false;
    outMs = (st.lastFedVideoPtsNs - st.presentationPtsNs) / 1000000;
    return true;
}

void PlaybackCore::serviceHold(int64_t nowNs) {
    const PipelineStats st = pipe_.stats();
    snap_.bufferedVideoBytes = videoQ_.bytes();
    snap_.bufferedAudioBytes = audioQ_.bytes();

    const size_t target = videoQ_.limits().targetBytes;
    const int64_t videoDurNs = videoQ_.bufferedDurationNs();
    // The packet cap or a healthy duration cushion (4 s) may bind long before
    // the 24 MiB remux byte goal on 10-20 Mbit/s WEB-DLs. Also escape if the
    // audio lane fills up while paused so IoHandoff's single demux thread can
    // never deadlock waiting on audioQ_.
    const bool durationReady =
        cfg_.refillTargetDurationNs > 0 && videoDurNs >= cfg_.refillTargetDurationNs;
    const bool audioBlockedEscape =
        holdPausedFirmware_ && !laneHasRoom(audioQ_) && !videoQ_.empty() &&
        videoQ_.bytes() > holdGoalBaseBytes_;
    const bool ready = !videoQ_.empty() &&
        (!laneHasRoom(videoQ_) || (target && videoQ_.bytes() >= target) ||
         durationReady || audioBlockedEscape);
    const size_t lowWater = videoLowWaterBytes();
    if (target > 0 && videoQ_.bytes() >= lowWater) cushionEstablished_ = true;
    // The same fact measured where it actually degrades: a lead that reached
    // the healthy mark once, then fell under the low mark, is a starvation in
    // progress whether or not any packet queue ever filled.
    int64_t leadMs = 0;
    const bool leadKnown = firmwareLeadMs(st, leadMs);
    if (leadKnown && leadMs >= cfg_.establishedLeadMs) cushionEstablished_ = true;

    if (holdReason_ == HoldReason::Switching) {
        if (!audioSwitch_.active) endHold();
        return;
    }

    if (holdReason_ == HoldReason::Seeking) {
        if (holdPausedFirmware_) {
            // A seek invalidated the old goal: only this segment's own bytes (or
            // its verified end) can reopen a transport this layer paused.
            if (mediaEndIngested() ||
                ready) {
                resumeFromHold(nowNs);
            } else if (nowNs - holdSinceNs_ > cfg_.holdBudgetNs) {
                holdTimedOut();
            }
            return;
        }
        if (holdAwaitingProgress_) {
            if (!awaitingLanding_ && observedProgressSince(st))
                endHold();
            else if (nowNs - holdSinceNs_ > cfg_.holdBudgetNs)
                holdTimedOut();
            return;
        }
        // A plain seek: the landing is the observed progress that ends the hold.
        if (!awaitingLanding_ && snap_.hasLanding) endHold();
        return;
    }

    if (holdReason_ == HoldReason::InitialFill) {
        // Playback is observed running only once a frame or presentation arrived;
        // the label clears then, not when Load or Play merely returned.
        if (snap_.state == CoreState::Playing &&
            (snap_.firstFrameSeen || snap_.hasPresentation || st.frameReady > 0 ||
             st.hasPresentationPts))
            endHold();
        else
            return;
    }

    if (holdReason_ == HoldReason::Refilling) {
        // The deadline is anchored to the episode start and wins at the exact
        // boundary, before any late progress/resume branch can beat it.
        if (nowNs - holdSinceNs_ >= cfg_.holdBudgetNs) {
            holdTimedOut();
            return;
        }
        if (holdAwaitingProgress_) {
            // Never clear on Play admission alone: this transport must produce
            // fresh progress first.
            if (observedProgressSince(st)) {
                endHold();
            }
            return;
        }
        // A verified end makes the target unreachable as a goal: the remaining
        // short tail resumes instead of buffering forever.
        if (mediaEndIngested()) {
            resumeFromHold(nowNs);
            return;
        }
        if (ready && (!laneHasRoom(videoQ_) || !laneHasRoom(audioQ_) ||
                      videoQ_.bytes() > holdGoalBaseBytes_)) {
            resumeFromHold(nowNs);
            return;
        }
        if (leadKnown && leadMs >= cfg_.healthyLeadMs) {
            resumeFromHold(nowNs);
            return;
        }
        return;
    }

    // None: enter Refilling only after a cushion was established and only once
    // the local video queue is genuinely exhausted (at or below the 1/8 target
    // low-water mark AND below starvedDurationNs when PTS are present). On
    // 10-20 Mbit/s WEB-DLs 3 MiB is still 1.5-2.5 s of playable video, so
    // pausing while videoQ_ holds >= 1.5 s is a self-inflicted stall.
    const bool queueDurationHealthy =
        cfg_.starvedDurationNs > 0 && videoDurNs >= cfg_.starvedDurationNs;
    const bool queueStarved =
        !queueDurationHealthy &&
        (target > 0 ? (videoQ_.bytes() <= lowWater) : videoQ_.empty());
    const bool leadStarved = leadKnown && leadMs <= cfg_.starvedLeadMs && queueStarved;
    const bool shouldRefill = leadKnown ? leadStarved : queueStarved;
    if (snap_.state == CoreState::Playing && snap_.firstFrameSeen &&
        !audioSwitch_.active && !awaitingLanding_ && cushionEstablished_ &&
        !mediaEndIngested() && shouldRefill) {
        enterHold(HoldReason::Refilling, nowNs);
        ++snap_.underruns;
        holdGoalBaseBytes_ = videoQ_.bytes();
        if (pipe_.pause()) {
            holdPausedFirmware_ = true;
        } else {
            endHold();
            fail("pipeline refused the buffering pause");
        }
    }
}

void PlaybackCore::tick(int64_t nowNs) {
    if (snap_.state == CoreState::Failed || snap_.state == CoreState::Done ||
        snap_.state == CoreState::Idle)
        return;
    // Active playback only: a paused session or a picture this layer paused for
    // a cushion refill consumes no landing/switch deadline budget.
    if (snap_.state == CoreState::Playing && !holdPausedFirmware_)
        activeNs_ += nowNs - lastTickNs_;
    lastTickNs_ = nowNs;

    serviceIo();
    serviceLifecycle(nowNs);
    pumpMedia(nowNs);
    serviceHold(nowNs);
    // After the feed, so target audio the pipeline accepted this tick counts as
    // this tick's evidence instead of waiting for the next one.
    serviceAudioSwitch();
}

LoadSpec PlaybackCore::loadSpecFor(const AudioRoute& audio, int64_t startNs) const {
    LoadSpec load;
    load.windowId = windowId_;
    load.videoCodec = route_.videoCodec;
    load.audioCodec = audio.attached() ? audio.wireCodec : "";
    load.needAudio = audio.attached() && !audio.earcBypass;
    load.earcBypass = audio.attached() && audio.earcBypass;
    load.width = route_.width;
    load.height = route_.height;
    load.fpsRate = route_.fpsRate;
    load.fpsScale = route_.fpsScale;
    load.ptsToDecodeNs = startNs;
    load.audioOptJson = audio.optInfoJson;
    load.immersiveAtmos = audio.attached() && audio.immersiveAtmos;
    load.dolbyProfile = route_.dolbyProfile;
    load.dolbyDualTrack = route_.dolbyDualTrack;
    load.dolbyElPresent = route_.hdr.dvElPresent;
    load.hdrInfoJson = buildHdrInfoPayload(route_.hdr);
    return load;
}

bool PlaybackCore::retirePipeline(std::string& error) {
    // This firmware refuses the in-place codec change; a switch is only a
    // reload, so the pipeline that decodes the old route is torn down and
    // proven torn down before a new one is loaded over it. False means nothing
    // was retired and the working route is untouched.
    if (!pipe_.unload(kSwitchRetireTimeoutMs, error)) {
        error = "the pipeline could not be retired: " +
                (error.empty() ? std::string("no teardown proof") : error);
        return false;
    }
    return true;
}

bool PlaybackCore::loadAudioRoute(const AudioRoute& audio, int streamIndex, int64_t resumeNs,
                                  std::string& error) {
    // The identity advances at admission: media of the route being left can no
    // longer be admitted against the one being established.
    ++key_.trackRevision;
    IoSelection selection;
    selection.video = route_.videoStreamIndex;
    selection.audio = streamIndex;
    selection.subtitle = -1;
    // The reader is positioned at the captured position BEFORE the Load, so the
    // reload resumes there instead of reopening the resource or asking again.
    selection.startNs = resumeNs;
    selection.transcodeAudioToAc3 = audio.softwareOutput;
    if (!io_.select(key_, selection)) {
        error = "the media selection was refused for this attempt";
        return false;
    }
    if (!io_.prepare(key_, selection)) {
        error = "the media prepare was refused for this attempt";
        return false;
    }
    // The queued media of the retired route belongs to a route that is no
    // longer admitted: dropped here, counted as stale, never submitted.
    fenceQueuedMedia();

    std::string loadError;
    loadErrorBase_ = pipe_.stats().errors;
    if (!pipe_.load(loadSpecFor(audio, resumeNs), loadError)) {
        error = "pipeline load failed: " + loadError;
        return false;
    }
    // The preparation acknowledgement this transaction waits for carries
    // exactly this identity.
    audioSwitch_.prepareKey = key_;
    audioSwitch_.prepareAcked = false;
    audioSwitch_.resumeNs = resumeNs;
    // A Load is a new pipeline generation and a new segment of the same
    // attempt: the fence, the tail, the EOS and the presentation of the retired
    // pipeline's segment do not survive it.
    snap_.segment = pipe_.stats().generation;
    snap_.hasPresentation = false;
    snap_.playingObserved = false;
    snap_.playAccepted = false;
    producerSetupAcknowledged_ = false;
    setupTargetNs_ = resumeNs;
    awaitingLanding_ = false;
    havePresentation_ = false;
    regressing_ = false;
    snap_.hasVerifiedPosition = false;
    snap_.hasLanding = false;
    snap_.firstFrameSeen = false;
    snap_.loadCompleted = false;
    audioTail_ = false;
    sched_.setAudioTail(false);
    sched_.onSeek();
    sched_.onStreamReprime(StreamKind::Audio, resumeNs);
    hasFedVideoPts_ = false;
    tailProgressed_ = false;
    eofSeen_ = false;
    eofWatermark_ = 0;
    eosSent_ = false;
    eosRequestId_ = 0;
    snap_.eosRequested = false;
    audioSwitch_.window.arm(resumeNs);
    audioSwitch_.startedActiveNs = activeNs_;
    // The stall and switch budgets are measured on the tick clock: the reload
    // does not move that baseline.
    lastProgressNs_ = lastTickNs_;
    if (audioSwitch_.paused) {
        // The fresh Load starts playing; the viewer's transport is pause, so it
        // is restored before anything is fed. A paused switch stays pending
        // until a resume supplies the evidence it owes.
        if (!pipe_.pause()) {
            error = "the pipeline refused to preserve pause across the reload";
            return false;
        }
        snap_.state = CoreState::Paused;
    }
    return true;
}

bool PlaybackCore::selectAudio(int streamIndex, std::string& error) {
    // A refusal before admission publishes its own result, but never over a
    // transaction in flight: that transaction's identity and verdict stay the
    // ones the viewer is waiting for.
    const auto refuse = [this, &error, streamIndex](const std::string& why) {
        if (!audioSwitch_.active) {
            audioSel_ = AudioSelectionResult{};
            audioSel_.requestedIndex = streamIndex;
            audioSel_.activeIndex = route_.audio.streamIndex;
            audioSel_.revision = key_.trackRevision;
            audioSel_.state = AudioSelectionState::Refused;
            audioSel_.reason = why;
        }
        error = why;
        return false;
    };
    if (snap_.state != CoreState::Playing && snap_.state != CoreState::Paused)
        return refuse("no playback to switch audio in");
    if (audioSwitch_.active) return refuse("an audio switch is already pending");
    // A switch would clobber the segment a seek has not landed yet.
    if (awaitingLanding_) return refuse("cannot switch audio while a seek is still pending");
    if (!inventory_) return refuse("no media inventory was published for this attempt");
    // The candidate is qualified by the same route decision the attempt started
    // with: an unsupported track is refused, never substituted or converted.
    const RoutePlan plan =
        planPlaybackRoute(inventory_->streams, inventory_->durationNs, streamIndex);
    if (!plan.playable())
        return refuse(plan.error.empty()
                          ? "audio track " + std::to_string(streamIndex) + " has no route"
                          : plan.error);
    if (plan.audio.streamIndex != streamIndex)
        return refuse("audio track " + std::to_string(streamIndex) + " is not the routed one");
    if (streamIndex == route_.audio.streamIndex) {
        // Already the routed track: there is nothing to switch and nothing to
        // prove.
        audioSel_ = AudioSelectionResult{};
        audioSel_.requestedIndex = streamIndex;
        audioSel_.activeIndex = streamIndex;
        audioSel_.revision = key_.trackRevision;
        audioSel_.state = AudioSelectionState::Applied;
        return true;
    }

    // The transaction begins by retiring the pipeline; a retirement that never
    // proved itself is refused here, while the working route is still untouched.
    std::string retireError;
    if (!retirePipeline(retireError)) return refuse(retireError);

    // The reload is a new pipeline generation: any hold that paused the retired
    // pipeline and its fill goal are invalidated (the fresh Load owns its own
    // transport, so no extra Play is posted here).
    holdPausedFirmware_ = false;
    holdAwaitingProgress_ = false;
    cushionEstablished_ = false;
    holdGoalBaseBytes_ = 0;
    if (snap_.state == CoreState::Playing)
        enterHold(HoldReason::Switching, nowNs());
    else
        endHold();

    // Snapshot what the reload must come back to: the working route, the
    // verified position, and the transport. The committed route_ keeps naming
    // the track that was proven until the switch (or its rollback) settles.
    audioSwitch_ = AudioSwitch{};
    audioSwitch_.previous = route_.audio.streamIndex;
    audioSwitch_.previousAudio = route_.audio;
    audioSwitch_.target = streamIndex;
    audioSwitch_.targetAudio = plan.audio;
    audioSwitch_.paused = snap_.state == CoreState::Paused;
    audioSwitch_.resumeNs = std::max<int64_t>(
        0, snap_.hasVerifiedPosition ? snap_.verifiedPositionNs
                                     : (havePresentation_ ? lastPresentationNs_ : 0));
    audioSwitch_.active = true;
    audioSwitch_.startedActiveNs = activeNs_;
    std::string reloadError;
    const bool loaded =
        loadAudioRoute(plan.audio, streamIndex, audioSwitch_.resumeNs, reloadError);
    // The request's own identity, published once and never rewritten: whatever the
    // transaction becomes afterwards (proven, restored, failed) keeps the track
    // and revision the viewer asked for.
    audioSel_ = AudioSelectionResult{};
    audioSel_.requestedIndex = streamIndex;
    audioSel_.activeIndex = route_.audio.streamIndex;
    audioSel_.revision = key_.trackRevision;
    audioSel_.state = AudioSelectionState::Pending;
    error.clear();
    if (!loaded) {
        // The pipeline that decoded the old route is gone: the only honest
        // outcomes left are a proven restoration or a playback error.
        beginAudioRestore(reloadError);
    }
    return true;
}

void PlaybackCore::audioSwitchFailure(const std::string& why) {
    if (!audioSwitch_.active) {
        fail(why);
        return;
    }
    if (audioSwitch_.restoring) {
        failAudioRestore(why);
        return;
    }
    beginAudioRestore(why);
}

void PlaybackCore::failAudioRestore(const std::string& why) {
    // Neither route can be established: this is a playback error, and no track
    // may be named merely because it was playing before the request.
    audioSwitch_.active = false;
    audioSwitch_.restoring = false;
    audioSwitch_.window.settle();
    audioSel_.state = AudioSelectionState::Failed;
    audioSel_.activeIndex = -1;
    route_.audio = AudioRoute{};
    audioSel_.reason = "audio switch failed (" + audioSwitch_.refusal +
                       ") and the previous track could not be restored: " + why;
    fail(audioSel_.reason);
}

void PlaybackCore::beginAudioRestore(const std::string& why) {
    audioSwitch_.refusal = why.empty() ? "the audio switch was not proven" : why;
    audioSwitch_.active = false;
    audioSwitch_.restoring = false;
    audioSwitch_.window.settle();
    audioSel_.state = AudioSelectionState::Restoring;
    audioSel_.reason = audioSwitch_.refusal;
    // One bounded restoration of the ORIGINAL track, at the captured position,
    // with a fresh pipeline and a new revision: the previous selection is never
    // assumed to still be live. Its media is fed against the previous route
    // again, while the committed route_ is unchanged by a switch that never
    // proved itself.
    audioSwitch_.target = audioSwitch_.previous;
    audioSwitch_.targetAudio = audioSwitch_.previousAudio;
    std::string restoreError;
    if (!retirePipeline(restoreError) ||
        !loadAudioRoute(audioSwitch_.previousAudio, audioSwitch_.previous,
                        audioSwitch_.resumeNs, restoreError)) {
        failAudioRestore(restoreError);
        return;
    }
    audioSwitch_.active = true;
    audioSwitch_.restoring = true;
}

void PlaybackCore::serviceAudioSwitch() {
    if (!audioSwitch_.active) return;
    // Committed only from the evidence this transaction requires: the producer
    // acknowledged the preparation it was posted, the new pipeline loaded,
    // target audio the pipeline accepted near the captured position, and a
    // fresh presentation from the new segment inside the landing tolerance.
    // Any one of them alone proves nothing.
    if (audioSwitch_.prepareAcked && audioSwitch_.window.qualifyingAccepted() &&
        snap_.hasLanding && transportObserved(pipe_.stats())) {
        audioSwitch_.window.settle();
        audioSwitch_.active = false;
        // Proven by its own evidence: only now does the committed route move, to
        // the track the pipeline is decoding (the previous one, for a rollback).
        route_.audio = audioSwitch_.targetAudio;
        audioSel_.activeIndex = audioSwitch_.target;
        if (audioSwitch_.restoring) {
            // The rollback is proven: the request was refused and the track that
            // was playing is decoding again.
            audioSel_.state = AudioSelectionState::Refused;
            audioSel_.reason = audioSwitch_.refusal;
            audioSwitch_.restoring = false;
        } else {
            audioSel_.state = AudioSelectionState::Applied;
            audioSel_.reason.clear();
        }
        return;
    }
    // The budget is active-playback time: a paused switch consumes none of it
    // and stays pending until a resume feeds the target track.
    if (activeNs_ - audioSwitch_.startedActiveNs <= cfg_.audioSwitchTimeoutNs) return;
    if (audioSwitch_.restoring) {
        failAudioRestore("the switch budget expired before the restoration could be proven");
        return;
    }
    beginAudioRestore("no accepted target audio near the captured position was proven within "
                      "the switch budget");
}

bool PlaybackCore::pause(std::string& error) {
    if (snap_.state != CoreState::Playing) {
        error = "not playing";
        return false;
    }
    // A hold-paused transport is already paused: never issue a second firmware
    // pause for the user's pause, and clear the hold so its refill can never
    // auto-resume a viewer pause.
    const bool alreadyPaused = holdPausedFirmware_;
    if (!alreadyPaused && !pipe_.pause()) {
        error = "pipeline refused pause";
        return false;
    }
    endHold();
    if (audioSwitch_.active) audioSwitch_.paused = true;
    snap_.state = CoreState::Paused;
    return true;
}

bool PlaybackCore::resume(std::string& error) {
    if (snap_.state != CoreState::Paused) {
        error = "not paused";
        return false;
    }
    // Baseline before the call: a PLAYING callback raised from inside Play() is
    // fresh evidence for this resume; the pre-pause callback is not.
    const uint64_t transport = pipe_.stats().playingCallbacks;
    if (!pipe_.play()) {
        error = "pipeline refused resume";
        return false;
    }
    snap_.playAccepted = pipe_.stats().playAccepted;
    // An accepted resume reopens feeding, but it is not transport observation:
    // stay pending (Loading -> SessionPhase::Starting) until a genuine PLAYING
    // callback arrives after this point.
    if (audioSwitch_.active) audioSwitch_.paused = false;
    resumeTransportBase_ = transport;
    resumePending_ = true;
    snap_.state = CoreState::Loading;
    const int64_t now = nowNs();
    startingStartNs_ = now;
    lastTickNs_ = now;
    cushionEstablished_ = false;
    enterHold(HoldReason::InitialFill, now);
    return true;
}

bool PlaybackCore::seek(int64_t targetNs, std::string& error) {
    if (snap_.state == CoreState::Draining) {
        error = "cannot seek while draining";
        return false;
    }
    if (snap_.state != CoreState::Playing && snap_.state != CoreState::Paused) {
        error = "not started";
        return false;
    }
    // A seek would move the segment and revision a pending switch is proving
    // itself with; the switch is bounded, so it is refused instead.
    if (audioSwitch_.active) {
        error = "cannot seek while an audio switch is pending";
        return false;
    }
    // A repeat seek to the position the current one is already verified at is
    // the same request the viewer already made: restarting the segment cannot
    // produce new evidence, only another landing that looks exactly like the
    // old sample. Leave the attempt where it is.
    if (!awaitingLanding_ && snap_.hasVerifiedPosition && snap_.verifiedPositionNs == targetNs)
        return true;
    // A new seek supersedes any earlier one: the landing fence and the
    // producer's acknowledgement both restart with this command.
    awaitingLanding_ = false;
    producerSetupAcknowledged_ = false;
    setupTargetNs_ = targetNs;
    // The seek moves the attempt to a new segment; the producer admits only the
    // new segment and drops everything already handed off for the old one.
    ++key_.segment;
    if (!io_.seek(key_, targetNs)) {
        error = "media seek was refused for this attempt";
        fail(error);
        return false;
    }
    if (!pipe_.flush()) {
        error = "pipeline flush failed";
        fail(error);
        return false;
    }
    pipe_.armSeek();
    // The handoff is NOT drained here: the producer may already have pushed the
    // new segment's first packets (a cached seek completes before the flush
    // returns), so stale keys are rejected at consumption time in drainFromIo
    // and a packet of the new segment is preserved.
    sched_.onSeek();
    sched_.setAudioTail(false);
    // The new segment's picture has not been fed yet: a tail cannot be proven.
    audioTail_ = false;
    hasFedVideoPts_ = false;
    tailProgressed_ = false;
    eofSeen_ = false;
    eofWatermark_ = 0;
    eosSent_ = false;
    eosRequestId_ = 0;
    snap_.eosRequested = false;
    // Requested, not observed: the previous presentation is not evidence that
    // this seek moved, and it may not be checkpointed as the new position.
    snap_.requestedStartNs = targetNs;
    snap_.hasLanding = false;
    snap_.hasVerifiedPosition = false;
    // The fence is armed AFTER the flush: only a presentation from the new
    // segment can land, and it stays closed until SeekCompleted arrives.
    armLanding(targetNs);
    snap_.segment = landingGeneration_;
    const int64_t now = nowNs();
    lastProgressNs_ = now;
    lastTickNs_ = now;
    // The new segment invalidates the old hold and its fill goal: no old
    // completion may resume it. A hold that paused the firmware stays paused
    // until the new segment's own cushion reaches the target (or its verified
    // end); an unpaused transport keeps running and the landing ends the hold.
    holdAwaitingProgress_ = false;
    cushionEstablished_ = false;
    holdGoalBaseBytes_ = 0;
    if (snap_.state == CoreState::Playing) {
        enterHold(HoldReason::Seeking, now);
    } else {
        endHold();
    }
    return true;
}

bool PlaybackCore::stop(std::string& cleanupError) {
    endHold();
    videoQ_.clear();
    audioQ_.clear();
    pending_.reset();
    if (snap_.state == CoreState::Idle) return true;

    // Media teardown: wake anything blocked in the producer, ask it to reclaim
    // the attempt, and wait a bounded time for the acknowledgement. The
    // producer owns its thread; nothing here joins it.
    io_.cancel(key_);
    io_.close(key_);
    const bool mediaClosed = waitMediaClosed(io_, key_, std::chrono::milliseconds(1500));

    std::string unloadError;
    const bool unloaded = pipe_.unload(1500, unloadError);
    if (!mediaClosed) {
        cleanupError = "media close was not acknowledged";
    } else if (!unloaded) {
        cleanupError = unloadError;
    }
    // The playback outcome stays what was observed: a teardown result never
    // rewrites a failure into a completion or the reverse.
    if (snap_.state != CoreState::Failed) snap_.state = CoreState::Done;
    return mediaClosed && unloaded;
}

} // namespace player
