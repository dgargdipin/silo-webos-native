#include "player/playback_core.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <set>

namespace player {
namespace {

int64_t steadyMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// Video codecs whose elementary packets are AVCC/MP4-framed in the container
// and must be Annex-B before Starfish sees them.
bool needsAnnexB(const std::string& ffmpegCodec) {
    return ffmpegCodec == "h264" || ffmpegCodec == "hevc";
}

} // namespace

RoutePlan planPlaybackRoute(const Demuxer& demux) {
    RoutePlan plan;
    plan.durationNs = demux.durationNs();

    std::vector<const StreamInfo*> videos;
    std::vector<const StreamInfo*> audios;
    for (const StreamInfo& s : demux.streams()) {
        if (s.kind == StreamKind::Video) videos.push_back(&s);
        else if (s.kind == StreamKind::Audio) audios.push_back(&s);
    }
    if (videos.empty()) {
        plan.error = "no video stream";
        return plan;
    }
    if (videos.size() > 1) {
        // Feeding two video tracks into one elementary stream reorders them.
        plan.error = "multiple video tracks are not supported";
        return plan;
    }
    const StreamInfo& v = *videos.front();
    plan.videoStreamIndex = v.index;
    plan.videoCodec = pipelineCodecName(v.codecName);
    plan.width = v.width;
    plan.height = v.height;
    plan.fpsRate = v.fpsRate;
    plan.fpsScale = v.fpsScale;
    if (plan.videoCodec.empty()) {
        plan.error = "unsupported video codec: " + v.codecName;
        return plan;
    }
    plan.needAnnexB = needsAnnexB(v.codecName);

    // Dolby Vision must be routed deliberately or refused; never as plain
    // HEVC/AV1 with the metadata ignored.
    if (v.hasDovi) {
        const DoviRoute dv = classifyDovi(v.dovi, v.codecName, (int)videos.size());
        if (dv == DoviRoute::None) {
            plan.error = "ambiguous or unsupported Dolby Vision profile " +
                         std::to_string(v.dovi.profile);
            return plan;
        }
        plan.dolbyProfile = v.dovi.profile;
        plan.dolbyDualTrack = v.dovi.elPresent;
    }

    plan.hasAudioStreams = !audios.empty();
    if (audios.empty()) return plan;

    // Highest-priority track overall. If it cannot be routed, refuse: never
    // silently substitute a lower-quality track.
    const StreamInfo* best = nullptr;
    int bestPriority = -1;
    for (const StreamInfo* a : audios) {
        const int priority = audioCodecPriority(a->codecName);
        if (priority > bestPriority) {
            bestPriority = priority;
            best = a;
        }
    }
    const std::string wire = pipelineCodecName(best->codecName);
    if (wire.empty()) {
        plan.error = "unsupported audio codec: " + best->codecName;
        return plan;
    }
    plan.audio = makeAudioRoute(best->index, best->codecName,
                                audioOptInfoJson(wire, best->channels, best->sampleRate,
                                                 best->profile, !best->extradata.empty()));
    plan.audio.wireCodec = wire; // named explicitly: passthrough of the source codec
    const std::string routeError = audioRouteError(plan.audio);
    if (!routeError.empty()) {
        plan.error = "audio route rejected: " + routeError;
        return plan;
    }
    return plan;
}

PlaybackCore::PlaybackCore(Demuxer& demux, PipelineAdapter& pipe, CoreConfig cfg)
    : demux_(demux),
      pipe_(pipe),
      cfg_(cfg),
      videoQ_(cfg.videoLimits),
      audioQ_(cfg.audioLimits) {}

int64_t PlaybackCore::nowMs() const { return steadyMs(); }

void PlaybackCore::fail(const std::string& why) {
    snap_.state = CoreState::Failed;
    if (snap_.error.empty()) snap_.error = why;
}

bool PlaybackCore::start(const StartSpec& spec, std::string& error) {
    if (snap_.state != CoreState::Idle) {
        error = "session already started";
        fail(error);
        return false;
    }
    route_ = planPlaybackRoute(demux_);
    if (!route_.playable()) {
        error = route_.error;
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
    // demuxer reading from zero and call that progress.
    if (spec.startNs > 0 && !demux_.seekToNs(spec.startNs)) {
        error = "resume seek failed";
        fail(error);
        return false;
    }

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
    if (spec.startNs > 0) sched_.onSeek();
    snap_.state = CoreState::Loading;
    stageStartMs_ = nowMs();
    lastProgressMs_ = stageStartMs_;
    return true;
}

bool PlaybackCore::pushPacket(Packet&& pkt) {
    PacketQueue& q = pkt.kind == StreamKind::Audio ? audioQ_ : videoQ_;
    if (q.push(std::move(pkt)) == PushResult::Ok) return true;
    return false;
}

bool PlaybackCore::drainFromDemux() {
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
        if (pkt.size() > cfg_.maxPacketBytes) {
            fail("packet exceeds the queue capacity (" + std::to_string(pkt.size()) + " bytes)");
            return false;
        }
        if (pkt.kind == StreamKind::Video && converter_.active()) {
            Packet converted;
            if (!converter_.convert(pkt, converted)) {
                fail("bitstream conversion failed");
                return false;
            }
            pkt = std::move(converted);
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
            const int64_t beganNs =
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now().time_since_epoch())
                    .count();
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
            const int64_t endedNs =
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now().time_since_epoch())
                    .count();
            out.elapsedNs = endedNs - beganNs;
            return out;
        });
    if (r.failed) {
        if (snap_.state != CoreState::Failed) fail("pipeline feed failed");
        return;
    }
    if (r.accepted > 0) lastProgressMs_ = nowMs();
}

void PlaybackCore::enterDraining(int64_t nowNs) {
    if (eosSent_) return;
    // EOS only after everything this layer owns has been accepted: an early
    // EOS permanently suppresses the tail.
    eosBaseline_ = pipe_.stats().endOfStream;
    generation_ = pipe_.stats().generation;
    if (!pipe_.pushEos()) {
        fail("EOS submission failed");
        return;
    }
    eosSent_ = true;
    snap_.eosRequested = true;
    snap_.state = CoreState::Draining;
    stageStartMs_ = nowNs;
    (void)nowNs;
}

void PlaybackCore::serviceLifecycle(int64_t nowNs) {
    const PipelineStats st = pipe_.stats();
    if (st.hasPresentationPts) {
        sched_.onPresentation(st.presentationPtsNs);
        snap_.hasPresentation = true;
        snap_.presentationNs = st.presentationPtsNs;
        lastProgressMs_ = nowNs;
        awaitingLanding_ = false;
    }
    if (st.frameReady != lastFrameReady_) {
        lastFrameReady_ = st.frameReady;
        if (st.frameReady > 0) snap_.firstFrameSeen = true;
        lastProgressMs_ = nowNs;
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
                stageStartMs_ = nowNs;
                lastProgressMs_ = nowNs;
                return;
            }
            const int64_t deadline =
                st.loaded ? cfg_.firstFrameTimeoutMs : cfg_.loadTimeoutMs;
            if (nowNs - stageStartMs_ > deadline * 1000000LL) {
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
            if (st.eosSettled && st.endOfStream > 0) {
                // Completion evidence from the settle path (see Draining).
                if (snap_.eosRequested || (eofSeen_ && videoQ_.empty() && audioQ_.empty()))
                    snap_.state = CoreState::Done;
                return;
            }
            const int64_t stallDeadline =
                snap_.firstFrameSeen ? cfg_.stallTimeoutMs : cfg_.firstFrameTimeoutMs;
            if (!awaitingLanding_ && nowNs - lastProgressMs_ > stallDeadline * 1000000LL) {
                fail(snap_.firstFrameSeen ? "playback stalled (no presentation or frames)"
                                          : "no first frame");
            }
            return;
        }
        case CoreState::Paused:
            return;
        case CoreState::Draining: {
            if (st.eosSettled && st.endOfStream > eosBaseline_ &&
                st.generation == generation_) {
                snap_.state = CoreState::Done;
                return;
            }
            if (nowNs - stageStartMs_ > cfg_.drainTimeoutMs * 1000000LL) {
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
    serviceLifecycle(nowNs);
    if (snap_.state == CoreState::Failed) return;
    if (snap_.state != CoreState::Playing) return;

    if (!drainFromDemux()) return;
    feedQueues(nowNs);

    // End of application work: hand the tail to the pipeline and let the
    // settling callback declare completion.
    if (eofSeen_ && !pending_ && videoQ_.empty() && audioQ_.empty()) {
        enterDraining(nowNs);
        return;
    }
    (void)lastAccepted_;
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
    // backoff, only the progress clock restarts.
    snap_.state = CoreState::Playing;
    lastProgressMs_ = nowMs();
    return true;
}

bool PlaybackCore::seek(int64_t targetNs, std::string& error) {
    if (snap_.state != CoreState::Playing && snap_.state != CoreState::Paused) {
        error = "not started";
        return false;
    }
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
    snap_.eosRequested = false;
    awaitingLanding_ = true;
    // Requested, not observed: presentation stays the last real sample until
    // a fresh callback lands.
    snap_.requestedStartNs = targetNs;
    lastProgressMs_ = nowMs();
    stageStartMs_ = lastProgressMs_;
    if (snap_.state == CoreState::Draining) snap_.state = CoreState::Playing;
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
