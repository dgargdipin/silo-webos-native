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

void PlayerSession::fail(const std::string& why) {
    snapshot_.state = SessionState::Failed;
    snapshot_.error = why;
}

void PlayerSession::publish() {
    snapshot_.disposition = route_.disposition;
    snapshot_.audioCandidates = route_.audioCandidates;
    if (!core_) return;
    const player::CoreSnapshot& c = core_->snapshot();
    snapshot_.hasPosition = c.hasPresentation;
    snapshot_.positionNs = c.hasPresentation ? c.presentationNs : 0;
    snapshot_.requestedPositionNs = c.requestedStartNs;
    snapshot_.firstFrameSeen = c.firstFrameSeen;
    snapshot_.fedVideo = c.fedVideo;
    snapshot_.fedAudio = c.fedAudio;
    snapshot_.skipped = c.skipped;
    snapshot_.refused = c.refused;
    snapshot_.error = c.error;
    switch (c.state) {
        case player::CoreState::Idle: snapshot_.state = SessionState::Idle; break;
        case player::CoreState::Loading: snapshot_.state = SessionState::Ready; break;
        case player::CoreState::Playing: snapshot_.state = SessionState::Playing; break;
        case player::CoreState::Paused: snapshot_.state = SessionState::Paused; break;
        case player::CoreState::Draining: snapshot_.state = SessionState::Playing; break;
        case player::CoreState::Done: snapshot_.state = SessionState::Stopped; break;
        case player::CoreState::Failed: snapshot_.state = SessionState::Failed; break;
    }
}

bool PlayerSession::open(const PlaybackRequest& request, std::string& error) {
    return openWithAudio(request, -1, error);
}

bool PlayerSession::openWithAudio(const PlaybackRequest& request, int audioStreamIndex,
                                  std::string& error) {
    snapshot_ = SessionSnapshot{};
    const MediaSource source = SourceResolver::probe(request.source.uri);
    if (!SourceResolver::supported(source.type)) {
        error = std::string("unsupported source type: ") + SourceResolver::typeName(source.type);
        fail(error);
        return false;
    }
    if (!source.available) {
        error = "source not available: " + source.uri;
        fail(error);
        return false;
    }
    std::string demuxError;
    const bool opened = source.type == SourceType::Http
                            ? demux_.openUrl(source.uri, demuxError)
                            : demux_.open(source.uri, demuxError);
    if (!opened) {
        error = "demux open failed: " + demuxError;
        fail(error);
        return false;
    }
    if (!pipeline_) {
        error = "no pipeline";
        fail(error);
        return false;
    }
    // The plan is decided before any pipeline call, so a disposition is
    // reported without having started anything.
    route_ = player::planPlaybackRoute(demux_, audioStreamIndex);
    snapshot_.disposition = route_.disposition;
    snapshot_.audioCandidates = route_.audioCandidates;
    snapshot_.videoStream = route_.videoStreamIndex;
    snapshot_.audioStream = route_.audio.streamIndex;
    snapshot_.durationNs = route_.durationNs;
    if (route_.disposition == player::RouteDisposition::AudioChoiceRequired) {
        // Ready, not Failed, and zero pipeline calls: the viewer chooses.
        snapshot_.state = SessionState::Ready;
        snapshot_.error = route_.error;
        error = route_.error;
        return false;
    }
    core_ = std::make_unique<player::PlaybackCore>(demux_, *pipeline_);
    player::PlaybackCore::StartSpec spec;
    spec.startNs = request.startPositionNs;
    spec.windowId = request.windowId;
    spec.audioStreamIndex = audioStreamIndex;
    if (!core_->start(spec, error)) {
        fail(error);
        core_.reset();
        return false;
    }
    pipelineLoaded_ = true;
    route_ = core_->route();
    snapshot_.requestedPositionNs = spec.startNs;
    publish();
    return true;
}

bool PlayerSession::play() {
    if (!core_) return false;
    std::string error;
    if (!core_->resume(error)) {
        // First play is owned by the pipeline's load-completed path; an
        // explicit play is only a resume from pause.
        if (snapshot_.state == SessionState::Paused) return false;
    }
    publish();
    return true;
}

bool PlayerSession::pause() {
    if (!core_) return false;
    std::string error;
    if (!core_->pause(error)) return false;
    publish();
    return true;
}

bool PlayerSession::seekToNs(int64_t targetNs) {
    if (!core_) return false;
    std::string error;
    if (!core_->seek(targetNs, error)) {
        fail(error);
        return false;
    }
    publish();
    return true;
}

bool PlayerSession::tick(int64_t nowNs) {
    if (!core_) return false;
    core_->tick(nowNs);
    publish();
    return snapshot_.state == SessionState::Playing;
}

bool PlayerSession::stop(std::string& error) {
    if (!core_) {
        snapshot_.state = SessionState::Stopped;
        return true;
    }
    core_->stop(error);
    pipelineLoaded_ = false;
    publish();
    core_.reset();
    if (!error.empty()) {
        snapshot_.state = SessionState::Failed;
        snapshot_.error = "unload failed: " + error;
        return false;
    }
    snapshot_.state = SessionState::Stopped;
    return true;
}

} // namespace media
