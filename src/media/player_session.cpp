#include "media/player_session.hpp"

#include "player/load_payload.hpp"

namespace media {

PlayerSession::PlayerSession(player::Demuxer& demux,
                             std::unique_ptr<player::PipelineAdapter> pipeline)
    : demux_(demux), pipeline_(std::move(pipeline)) {}

PlayerSession::~PlayerSession() {
    if (pipelineLoaded_ && pipeline_) {
        std::string err;
        pipeline_->unload(500, err);
        pipelineLoaded_ = false;
    }
}

void PlayerSession::terminalFailure(const std::string& why) {
    snapshot_.phase = SessionPhase::Terminal;
    if (snapshot_.outcome == SessionOutcome::None) snapshot_.outcome = SessionOutcome::Failed;
    snapshot_.error = why;
    snapshot_.state = SessionState::Failed;
}

void PlayerSession::publishRoute() {
    snapshot_.disposition = route_.disposition;
    snapshot_.audioCandidates = route_.audioCandidates;
    snapshot_.videoStream = route_.videoStreamIndex;
    snapshot_.audioStream = route_.audio.streamIndex;
    snapshot_.durationNs = route_.durationNs;
}

void PlayerSession::publish() {
    publishRoute();
    if (!core_) {
        // Terminal state published by teardown or a pre-load refusal.
        return;
    }
    const player::CoreSnapshot& c = core_->snapshot();
    const player::PipelineStats st = pipeline_ ? pipeline_->stats() : player::PipelineStats{};
    snapshot_.segment = c.segment;
    snapshot_.loadCompleted = st.loaded;
    snapshot_.playAccepted = st.playAccepted;
    snapshot_.playingObserved = st.playingObserved;
    snapshot_.requestedPositionNs = c.requestedStartNs;
    snapshot_.hasObservedPosition = c.hasPresentation;
    snapshot_.observedPositionNs = c.hasPresentation ? c.presentationNs : 0;
    snapshot_.hasPosition = c.hasVerifiedPosition;
    snapshot_.positionNs = c.hasVerifiedPosition ? c.verifiedPositionNs : 0;
    snapshot_.positionVerified = c.hasVerifiedPosition;
    snapshot_.hasLanding = c.hasLanding;
    snapshot_.landingNs = c.landingNs;
    snapshot_.landingTargetNs = c.landingTargetNs;
    snapshot_.firstFrameSeen = c.firstFrameSeen;
    snapshot_.hdr = c.hdr;
    snapshot_.fedVideo = c.fedVideo;
    snapshot_.fedAudio = c.fedAudio;
    snapshot_.skipped = c.skipped;
    snapshot_.refused = c.refused;
    if (!c.error.empty()) snapshot_.error = c.error;

    // Completion is observed, never set by an operation: the phase follows
    // the core's own state and the pipeline evidence behind it.
    const bool cleanupOwed = pipelineLoaded_;
    switch (c.state) {
        case player::CoreState::Idle:
            break;
        case player::CoreState::Loading:
            snapshot_.phase = st.loaded ? SessionPhase::Starting : SessionPhase::Loading;
            break;
        case player::CoreState::Playing:
            snapshot_.phase = c.seekPending ? SessionPhase::Seeking : SessionPhase::Playing;
            break;
        case player::CoreState::Paused:
            snapshot_.phase = c.seekPending ? SessionPhase::Seeking : SessionPhase::Paused;
            break;
        case player::CoreState::Draining:
            snapshot_.phase = SessionPhase::Draining;
            break;
        case player::CoreState::Done:
            snapshot_.phase = SessionPhase::Terminal;
            if (snapshot_.outcome == SessionOutcome::None)
                snapshot_.outcome = SessionOutcome::NaturalEnd;
            break;
        case player::CoreState::Failed:
            snapshot_.phase = SessionPhase::Terminal;
            if (snapshot_.outcome == SessionOutcome::None)
                snapshot_.outcome = SessionOutcome::Failed;
            break;
    }
    if (snapshot_.phase == SessionPhase::Terminal)
        snapshot_.cleanup = cleanupOwed ? CleanupResult::Pending : CleanupResult::NotRequired;

    switch (snapshot_.phase) {
        case SessionPhase::Idle:
            snapshot_.state = SessionState::Idle;
            break;
        case SessionPhase::Opening:
        case SessionPhase::ChoosingAudio:
        case SessionPhase::Preparing:
        case SessionPhase::Loading:
        case SessionPhase::Starting:
            snapshot_.state = SessionState::Ready;
            break;
        case SessionPhase::Paused:
            snapshot_.state = SessionState::Paused;
            break;
        case SessionPhase::Terminal:
            snapshot_.state = snapshot_.outcome == SessionOutcome::Failed ? SessionState::Failed
                                                                         : SessionState::Stopped;
            break;
        default:
            snapshot_.state = SessionState::Playing;
            break;
    }
}

bool PlayerSession::open(const PlaybackRequest& request, std::string& error) {
    return begin(request, -1, error);
}

bool PlayerSession::openWithAudio(const PlaybackRequest& request, int audioStreamIndex,
                                  std::string& error) {
    return begin(request, audioStreamIndex, error);
}

bool PlayerSession::begin(const PlaybackRequest& request, int audioStreamIndex,
                          std::string& error) {
    if (snapshot_.phase != SessionPhase::Idle) {
        // A live or not-yet-cleaned attempt is not replaced by a second open:
        // the caller must stop it first. A terminal attempt whose cleanup
        // already resolved may be replaced by a new attempt.
        const bool reusable = snapshot_.phase == SessionPhase::Terminal &&
                              snapshot_.cleanup != CleanupResult::Pending;
        if (!reusable) {
            error = snapshot_.cleanup == CleanupResult::Pending
                        ? "previous attempt is still awaiting cleanup"
                        : "session already open";
            return false;
        }
    }
    const uint64_t attempt = snapshot_.attempt + 1;
    snapshot_ = SessionSnapshot{};
    route_ = player::RoutePlan{};
    core_.reset();
    pipelineLoaded_ = false;
    snapshot_.attempt = attempt;
    snapshot_.phase = SessionPhase::Opening;
    snapshot_.state = SessionState::Ready;
    request_ = request;

    const MediaSource source = SourceResolver::probe(request.source.uri);
    if (!SourceResolver::supported(source.type)) {
        error = std::string("unsupported source type: ") + SourceResolver::typeName(source.type);
        terminalFailure(error);
        return false;
    }
    if (!source.available) {
        error = "source not available: " + source.uri;
        terminalFailure(error);
        return false;
    }
    std::string demuxError;
    const bool opened = source.type == SourceType::Http
                            ? demux_.openUrl(source.uri, demuxError)
                            : demux_.open(source.uri, demuxError);
    if (!opened) {
        error = "demux open failed: " + demuxError;
        terminalFailure(error);
        return false;
    }
    if (!pipeline_) {
        error = "no pipeline";
        terminalFailure(error);
        return false;
    }
    // The plan is decided before any pipeline call, so a disposition is
    // reported without having started anything.
    route_ = player::planPlaybackRoute(demux_, audioStreamIndex);
    publishRoute();
    if (route_.disposition == player::RouteDisposition::AudioChoiceRequired) {
        // The resource stays open: a choice resolves this attempt without a
        // second open and without starting the pipeline.
        snapshot_.phase = SessionPhase::ChoosingAudio;
        snapshot_.error = route_.error;
        error = route_.error;
        return false;
    }
    if (!route_.playable()) {
        error = route_.error.empty() ? "route is not playable" : route_.error;
        terminalFailure(error);
        return false;
    }
    return startCore(audioStreamIndex, error);
}

bool PlayerSession::startCore(int audioStreamIndex, std::string& error) {
    snapshot_.phase = SessionPhase::Preparing;
    core_ = std::make_unique<player::PlaybackCore>(demux_, *pipeline_);
    player::PlaybackCore::StartSpec spec;
    spec.startNs = request_.startPositionNs;
    spec.windowId = request_.windowId;
    spec.audioStreamIndex = audioStreamIndex;
    if (!core_->start(spec, error)) {
        // The failure may follow a successful Load (e.g. refused HDR
        // signalling): a loaded pipeline is a cleanup that is owed.
        pipelineLoaded_ = pipeline_->stats().loaded;
        snapshot_.cleanup = pipelineLoaded_ ? CleanupResult::Pending : CleanupResult::NotRequired;
        core_.reset();
        terminalFailure(error);
        return false;
    }
    pipelineLoaded_ = true;
    route_ = core_->route();
    snapshot_.requestedPositionNs = spec.startNs;
    publish();
    return true;
}

bool PlayerSession::chooseAudio(int streamIndex) {
    if (snapshot_.phase != SessionPhase::ChoosingAudio) {
        // Not an audio-choice decision: never a silent reopen.
        return false;
    }
    const player::RoutePlan plan = player::planPlaybackRoute(demux_, streamIndex);
    if (!plan.playable()) {
        // Stay in ChoosingAudio: the viewer can pick another candidate.
        snapshot_.error = plan.error.empty() ? "chosen audio track has no route" : plan.error;
        return false;
    }
    route_ = plan;
    snapshot_.error.clear();
    std::string error;
    if (!startCore(streamIndex, error)) {
        snapshot_.error = error;
        return false;
    }
    return true;
}

bool PlayerSession::play() {
    if (snapshot_.phase != SessionPhase::Paused) return false;
    std::string error;
    if (!core_ || !core_->resume(error)) {
        snapshot_.error = error;
        return false;
    }
    publish();
    return true;
}

bool PlayerSession::pause() {
    if (snapshot_.phase != SessionPhase::Playing || !core_) return false;
    std::string error;
    if (!core_->pause(error)) {
        snapshot_.error = error;
        return false;
    }
    publish();
    return true;
}

bool PlayerSession::seekToNs(int64_t targetNs) {
    if (snapshot_.phase != SessionPhase::Playing && snapshot_.phase != SessionPhase::Paused &&
        snapshot_.phase != SessionPhase::Seeking) {
        return false;
    }
    if (!core_) return false;
    std::string error;
    if (!core_->seek(targetNs, error)) {
        snapshot_.error = error;
        publish();
        return false;
    }
    publish();
    return true;
}

bool PlayerSession::tick(int64_t nowNs) {
    if (!core_) return false;
    core_->tick(nowNs);
    publish();
    return snapshot_.phase == SessionPhase::Playing;
}

bool PlayerSession::stop(std::string& cleanupError, SessionOutcome reason) {
    if (snapshot_.phase == SessionPhase::Idle) {
        snapshot_.phase = SessionPhase::Terminal;
        snapshot_.outcome = reason;
        snapshot_.state = reason == SessionOutcome::Failed ? SessionState::Failed
                                                           : SessionState::Stopped;
        snapshot_.cleanup = CleanupResult::NotRequired;
        return true;
    }
    // The playback outcome is what was observed; `reason` only names a
    // teardown that started before any completion or failure was seen.
    if (snapshot_.outcome == SessionOutcome::None) snapshot_.outcome = reason;
    snapshot_.phase = SessionPhase::Unloading;
    snapshot_.cleanup = CleanupResult::Pending;

    std::string unloadError;
    bool unloaded = true;
    if (core_) {
        unloaded = core_->stop(unloadError);
    } else if (pipelineLoaded_ && pipeline_) {
        unloaded = pipeline_->unload(1500, unloadError);
    }
    pipelineLoaded_ = false;
    core_.reset();

    snapshot_.phase = SessionPhase::Terminal;
    snapshot_.cleanup = unloaded ? CleanupResult::Succeeded : CleanupResult::Failed;
    snapshot_.cleanupError = unloaded ? std::string() : unloadError;
    cleanupError = unloaded ? std::string() : unloadError;
    snapshot_.state = snapshot_.outcome == SessionOutcome::Failed ? SessionState::Failed
                                                                 : SessionState::Stopped;
    if (!unloaded) return false;
    return true;
}

} // namespace media
