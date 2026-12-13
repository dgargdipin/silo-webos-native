#include "player/playback_core.hpp"

#include <algorithm>
#include <chrono>

namespace player {
namespace {

int64_t steadyNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// Video codecs whose elementary packets are AVCC/MP4-framed in the container
// and must be Annex-B before Starfish sees them.
bool needsAnnexB(const std::string& ffmpegCodec) {
    return ffmpegCodec == "h264" || ffmpegCodec == "hevc";
}

AudioCandidate makeCandidate(const StreamInfo& stream) {
    AudioCandidate candidate;
    candidate.streamIndex = stream.index;
    candidate.codec = stream.codecName;
    candidate.wireCodec = pipelineCodecName(stream.codecName);
    candidate.supported =
        audioRouteError(makeAudioRoute(stream.index, stream.codecName)).empty();
    candidate.channels = stream.channels;
    candidate.sampleRate = stream.sampleRate;
    return candidate;
}

bool routeAudio(RoutePlan& plan, const StreamInfo& stream) {
    const AudioCandidate candidate = makeCandidate(stream);
    if (!candidate.supported) return false;
    plan.audio = makeAudioRoute(stream.index, stream.codecName,
                                audioOptInfoJson(candidate.wireCodec, stream.channels,
                                                 stream.sampleRate, stream.profile,
                                                 !stream.extradata.empty()));
    plan.audio.wireCodec = candidate.wireCodec; // passthrough of the source codec
    const std::string routeError = audioRouteError(plan.audio);
    if (!routeError.empty()) {
        plan.disposition = RouteDisposition::Unsupported;
        plan.error = "audio route rejected: " + routeError;
        return false;
    }
    return true;
}

} // namespace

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
    plan.videoCodec = pipelineCodecName(v.codecName);
    plan.width = v.width;
    plan.height = v.height;
    plan.fpsRate = v.fpsRate;
    plan.fpsScale = v.fpsScale;
    if (plan.videoCodec.empty()) {
        plan.disposition = RouteDisposition::Unsupported;
        plan.error = "unsupported video codec: " + v.codecName;
        return plan;
    }
    plan.needAnnexB = needsAnnexB(v.codecName);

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
        plan.dolbyDualTrack = v.dovi.elPresent;
        plan.hdr.dvCompatibilityId = v.dovi.blSignalCompatibilityId;
        plan.hdr.dvBlPresent = v.dovi.blPresent;
        plan.hdr.dvElPresent = v.dovi.elPresent;
        plan.hdr.dvRpuPresent = v.dovi.rpuPresent;
    } else if (hasDolbyVisionTag(v.codecTag)) {
        // The tag alone is a DV declaration whose configuration was not
        // parsed: playing it as plain HEVC would drop the DV signalling.
        plan.disposition = RouteDisposition::Unsupported;
        plan.error = "Dolby Vision tag " + v.codecTag + " without DOVI metadata";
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
        if (!routeAudio(plan, *chosen)) {
            if (plan.error.empty())
                plan.error = "chosen audio track has no route: " + chosen->codecName;
            plan.disposition = RouteDisposition::Unsupported;
            return plan;
        }
        return plan;
    }

    // Highest-priority track overall. If it cannot be routed, the viewer
    // chooses: an automatic substitution would be a fidelity decision.
    const StreamInfo* best = nullptr;
    int bestPriority = -1;
    for (const StreamInfo* a : audios) {
        const int priority = audioCodecPriority(a->codecName);
        if (priority > bestPriority) {
            bestPriority = priority;
            best = a;
        }
    }
    if (routeAudio(plan, *best)) return plan;
    const bool alternative = std::any_of(
        plan.audioCandidates.begin(), plan.audioCandidates.end(),
        [best](const AudioCandidate& c) { return c.supported && c.streamIndex != best->index; });
    plan.disposition =
        alternative ? RouteDisposition::AudioChoiceRequired : RouteDisposition::Unsupported;
    if (plan.error.empty())
        plan.error = (alternative ? "audio track choice required: "
                                  : "unsupported audio codec: ") +
                     best->codecName;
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

PlaybackCore::PlaybackCore(Demuxer& demux, PipelineAdapter& pipe, CoreConfig cfg)
    : demux_(demux),
      pipe_(pipe),
      cfg_(cfg),
      sched_(cfg.feed),
      videoQ_(cfg.videoLimits),
      audioQ_(cfg.audioLimits) {
    if (!cfg_.clockNs) cfg_.clockNs = steadyNs;
}

int64_t PlaybackCore::nowNs() const { return cfg_.clockNs(); }

void PlaybackCore::fail(const std::string& why) {
    snap_.state = CoreState::Failed;
    if (snap_.error.empty()) snap_.error = why;
}

void PlaybackCore::armLanding() {
    const PipelineStats st = pipe_.stats();
    landingFrameBase_ = st.frameReady;
    landingArmedActiveNs_ = activeNs_;
    awaitingLanding_ = true;
    snap_.firstFrameSeen = false;
    snap_.hasLanding = false;
}

bool PlaybackCore::start(const StartSpec& spec, std::string& error) {
    if (snap_.state != CoreState::Idle) {
        error = "session already started";
        fail(error);
        return false;
    }
    route_ = planPlaybackRoute(demux_, spec.audioStreamIndex);
    if (!route_.playable()) {
        error = route_.error.empty() ? "route is not playable" : route_.error;
        fail(error);
        return false;
    }
    snap_.requestedStartNs = spec.startNs;

    if (route_.needAnnexB) {
        const StreamInfo* v = nullptr;
        for (const StreamInfo& s : demux_.streams())
            if (s.index == route_.videoStreamIndex) v = &s;
        if (!v || !converter_.open(v->codecName, v->extradata)) {
            error = "bitstream conversion is unavailable for " + route_.videoCodec;
            fail(error);
            return false;
        }
    }
    // Select the active audio track in the demuxer (readNext also filters,
    // this keeps the demuxer contract explicit for other readers).
    if (route_.audio.streamIndex >= 0) demux_.selectAudioStream(route_.audio.streamIndex);

    // Resume is a demux seek: filling ptsToDecodeNs alone would leave the
    // demuxer reading from zero and call that progress. It also owes a
    // landing, exactly like a runtime seek.
    if (spec.startNs > 0 && !demux_.seekToNs(spec.startNs)) {
        error = "resume seek failed";
        fail(error);
        return false;
    }
    if (spec.startNs > 0) armLanding();

    LoadSpec load;
    load.windowId = spec.windowId;
    load.videoCodec = route_.videoCodec;
    load.audioCodec = route_.audio.attached() ? route_.audio.wireCodec : "";
    load.needAudio = route_.audio.attached();
    load.width = route_.width;
    load.height = route_.height;
    load.fpsRate = route_.fpsRate;
    load.fpsScale = route_.fpsScale;
    load.ptsToDecodeNs = spec.startNs;
    load.audioOptJson = route_.audio.optInfoJson;
    load.dolbyProfile = route_.dolbyProfile;
    load.dolbyDualTrack = route_.dolbyDualTrack;
    std::string loadError;
    if (!pipe_.load(load, loadError)) {
        error = "pipeline load failed: " + loadError;
        fail(error);
        return false;
    }
    const std::string hdrPayload = buildHdrInfoPayload(route_.hdr);
    if (!hdrPayload.empty()) pipe_.setHdrInfo(hdrPayload);
    if (spec.startNs > 0) sched_.onSeek();
    snap_.state = CoreState::Loading;
    stageStartNs_ = nowNs();
    lastProgressNs_ = stageStartNs_;
    lastTickNs_ = stageStartNs_;
    return true;
}

bool PlaybackCore::pushPacket(Packet&& pkt) {
    PacketQueue& q = pkt.kind == StreamKind::Audio ? audioQ_ : videoQ_;
    if (q.push(std::move(pkt)) == PushResult::Ok) return true;
    return false;
}

bool PlaybackCore::drainFromDemux(int64_t nowNs) {
    // Every stream that has a queued head is blocked by the horizon or a
    // backoff: reading more would only grow the queues. A stream with an
    // empty queue may still have packets in the demux, so it keeps reading.
    const bool allQueuedBlocked = videoQ_.head() != nullptr &&
                                  (!route_.audio.attached() || audioQ_.head() != nullptr) &&
                                  sched_.nextWakeDelayNs(nowNs, videoQ_, audioQ_) > 0;
    if (allQueuedBlocked) return true;

    for (int i = 0; i < cfg_.maxReadsPerTick && !eofSeen_ && !demuxFailed_; ++i) {
        // A retained packet must be placed before reading anything new, or
        // the demuxer advances past it and the packet is lost.
        if (pending_) {
            Packet retry = *pending_;
            if (!pushPacket(std::move(retry))) break;
            pending_.reset();
        }
        if (videoQ_.size() >= videoQ_.limits().maxPackets ||
            audioQ_.size() >= audioQ_.limits().maxPackets)
            break;

        Packet pkt;
        if (!demux_.readNext(pkt)) {
            if (demux_.eof()) {
                eofSeen_ = true;
            } else {
                // A demux error is not end of stream.
                demuxFailed_ = true;
                fail("demux read failed: " + demux_.error());
            }
            break;
        }

        const bool wanted =
            (pkt.kind == StreamKind::Video && pkt.streamIndex == route_.videoStreamIndex) ||
            (pkt.kind == StreamKind::Audio && route_.audio.attached() &&
             pkt.streamIndex == route_.audio.streamIndex);
        if (!wanted) {
            ++snap_.skipped; // other tracks, subtitles, data: never submitted
            continue;
        }
        if (pkt.kind == StreamKind::Video && converter_.active()) {
            Packet converted;
            if (!converter_.convert(pkt, converted)) {
                fail("bitstream conversion failed");
                return false;
            }
            pkt = std::move(converted);
        }
        // Annex-B framing grows a packet: the capacity check belongs after
        // conversion, and a packet above the destination queue's byte
        // capacity can never be queued (it would sit in pending_ forever).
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
    return !demuxFailed_;
}

void PlaybackCore::feedQueues(int64_t nowNs) {
    const FeedPumpResult r = sched_.pump(
        nowNs, videoQ_, audioQ_,
        [this](FeedChoice, const Packet& p) -> FeedOutcome {
            FeedOutcome out;
            const int64_t beganNs = cfg_.clockNs();
            const bool belongs =
                (p.kind == StreamKind::Video && p.streamIndex == route_.videoStreamIndex) ||
                (p.kind == StreamKind::Audio && packetBelongsToAudioRoute(route_.audio, p));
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
                    if (p.kind == StreamKind::Video) ++snap_.fedVideo;
                    else ++snap_.fedAudio;
                } else if (res == FeedResult::BufferFull) {
                    out.attempt = FeedAttempt::Refused;
                    ++snap_.refused;
                } else {
                    fail("pipeline refused a packet");
                    out.attempt = FeedAttempt::Failed;
                }
            }
            // Transport acceptance is pacing information only: it never
            // counts as playback progress.
            out.elapsedNs = cfg_.clockNs() - beganNs;
            return out;
        });
    if (r.failed) {
        if (snap_.state != CoreState::Failed) fail("pipeline feed failed");
    }
}

void PlaybackCore::enterDraining(int64_t nowNs) {
    if (eosSent_) return;
    // Never end a segment whose seek has not landed: an early EOS suppresses
    // the tail permanently.
    if (awaitingLanding_) return;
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

    // Fresh evidence only. hasPresentationPts is sticky adapter state, so it
    // is never progress by itself; a repeated presentation PTS is not either.
    const bool frameAdvanced = st.frameReady != lastFrameReady_;
    if (frameAdvanced) {
        lastFrameReady_ = st.frameReady;
        lastProgressNs_ = nowNs;
        if (st.frameReady > 0) snap_.firstFrameSeen = true;
    }
    if (st.hasPresentationPts) {
        if (st.presentationPtsNs != lastPresentationNs_) {
            lastPresentationNs_ = st.presentationPtsNs;
            lastProgressNs_ = nowNs;
        }
        sched_.onPresentation(st.presentationPtsNs);
        snap_.hasPresentation = true;
        snap_.presentationNs = st.presentationPtsNs;
    }
    // A seek lands only on a frame decoded after the flush that publishes a
    // presentation; the pre-seek sample says nothing about the new segment.
    if (awaitingLanding_ && st.frameReady > landingFrameBase_ && st.hasPresentationPts) {
        awaitingLanding_ = false;
        snap_.firstFrameSeen = true;
        snap_.hasLanding = true;
        snap_.landingNs = st.presentationPtsNs;
        lastProgressNs_ = nowNs;
    }

    switch (snap_.state) {
        case CoreState::Loading: {
            if (st.startupFailed) {
                fail("pipeline rejected playback start" + (st.lastError.empty()
                                                               ? std::string()
                                                               : ": " + st.lastError));
                return;
            }
            if (st.errors > 0 && st.lastError.size()) {
                fail("pipeline error: " + st.lastError);
                return;
            }
            // Feed only once the firmware reports the load completed and the
            // playing callback has been observed (Play is owned by that path).
            if (st.loaded && st.playingObserved) {
                snap_.state = CoreState::Playing;
                stageStartNs_ = nowNs;
                lastProgressNs_ = nowNs;
                firstFrameDeadlineNs_ = nowNs + cfg_.firstFrameTimeoutNs;
                return;
            }
            const int64_t deadline =
                st.loaded ? cfg_.firstFrameTimeoutNs : cfg_.loadTimeoutNs;
            if (nowNs - stageStartNs_ > deadline) {
                fail(st.loaded ? "pipeline never started playing"
                               : "pipeline load timed out");
            }
            return;
        }
        case CoreState::Playing: {
            if (st.startupFailed || (st.errors > 0 && st.lastError.size())) {
                fail("pipeline error: " + (st.lastError.empty() ? "startup failed"
                                                                : st.lastError));
                return;
            }
            if (awaitingLanding_) {
                if (activeNs_ - landingArmedActiveNs_ > cfg_.landingTimeoutNs)
                    fail("seek did not land: no presentation from the new segment");
                return;
            }
            if (!snap_.firstFrameSeen) {
                // Absolute: accepted packets can never defer it.
                if (nowNs >= firstFrameDeadlineNs_) fail("no first frame");
                return;
            }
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

void PlaybackCore::tick(int64_t nowNs) {
    if (snap_.state == CoreState::Failed || snap_.state == CoreState::Done ||
        snap_.state == CoreState::Idle)
        return;
    // Active playback only: a paused session consumes no deadline budget.
    if (snap_.state == CoreState::Playing) activeNs_ += nowNs - lastTickNs_;
    lastTickNs_ = nowNs;

    serviceLifecycle(nowNs);
    if (snap_.state != CoreState::Playing) return;

    if (!drainFromDemux(nowNs)) return;
    feedQueues(nowNs);

    // End of application work: hand the tail to the pipeline and let the
    // settling callback declare completion.
    if (eofSeen_ && !pending_ && videoQ_.empty() && audioQ_.empty()) {
        enterDraining(nowNs);
    }
    snap_.nextWakeDelayNs = sched_.nextWakeDelayNs(nowNs, videoQ_, audioQ_);
}

bool PlaybackCore::pause(std::string& error) {
    if (snap_.state != CoreState::Playing) {
        error = "not playing";
        return false;
    }
    if (!pipe_.pause()) {
        error = "pipeline refused pause";
        return false;
    }
    snap_.state = CoreState::Paused;
    return true;
}

bool PlaybackCore::resume(std::string& error) {
    if (snap_.state != CoreState::Paused) {
        error = "not paused";
        return false;
    }
    if (!pipe_.play()) {
        error = "pipeline refused resume";
        return false;
    }
    // Ordinary resume: the scheduler keeps its accepted-media pacing and
    // backoff, only the progress clock restarts. A pending seek keeps its
    // suspended landing requirement.
    snap_.state = CoreState::Playing;
    lastProgressNs_ = nowNs();
    lastTickNs_ = lastProgressNs_;
    firstFrameDeadlineNs_ = lastProgressNs_ + cfg_.firstFrameTimeoutNs;
    return true;
}

bool PlaybackCore::seek(int64_t targetNs, std::string& error) {
    if (snap_.state != CoreState::Playing && snap_.state != CoreState::Paused) {
        error = "not started";
        return false;
    }
    // Baselines before the flush: evidence from the old segment must not
    // satisfy the landing requirement.
    armLanding();
    if (!demux_.seekToNs(targetNs)) {
        error = "demux seek failed";
        fail(error);
        return false;
    }
    if (!pipe_.flush()) {
        error = "pipeline flush failed";
        fail(error);
        return false;
    }
    pipe_.armSeek();
    if (converter_.active() && !converter_.reset()) {
        error = "bitstream reset failed";
        fail(error);
        return false;
    }
    sched_.onSeek();
    videoQ_.clear();
    audioQ_.clear();
    pending_.reset();
    eofSeen_ = false;
    demuxFailed_ = false;
    eosSent_ = false;
    eosRequestId_ = 0;
    snap_.eosRequested = false;
    // Requested, not observed: presentation stays the last real sample until
    // a fresh callback lands.
    snap_.requestedStartNs = targetNs;
    lastProgressNs_ = nowNs();
    lastTickNs_ = lastProgressNs_;
    return true;
}

void PlaybackCore::stop(std::string& error) {
    if (snap_.state == CoreState::Idle) return;
    videoQ_.clear();
    audioQ_.clear();
    pending_.reset();
    if (!pipe_.unload(1500, error)) {
        fail("unload failed: " + error);
        return;
    }
    if (snap_.state != CoreState::Failed) snap_.state = CoreState::Done;
}

} // namespace player
