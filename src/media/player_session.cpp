#include "media/player_session.hpp"

#include <algorithm>

#include "player/load_payload.hpp"

namespace media {

PlayerSession::PlayerSession(player::Demuxer& demux,
                             std::unique_ptr<player::PipelineAdapter> pipeline)
    : demux_(demux), pipeline_(std::move(pipeline)) {}

PlayerSession::~PlayerSession() {
    if (pipelineLoaded_ && pipeline_) {
        std::string err;
        pipeline_->unload(500, err);
    }
}

void PlayerSession::fail(const std::string& why) {
    snapshot_.state = SessionState::Failed;
    snapshot_.error = why;
}

bool PlayerSession::open(const PlaybackRequest& request, std::string& error) {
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

    const player::StreamInfo* video = demux_.findStream(player::StreamKind::Video);
    if (!video || player::pipelineCodecName(video->codecName).empty()) {
        error = "no supported video stream";
        fail(error);
        return false;
    }
    // One audio track: the highest Kodi-priority supported codec wins.
    const player::StreamInfo* audio = nullptr;
    int bestPriority = -1;
    for (const player::StreamInfo& st : demux_.streams()) {
        if (st.kind != player::StreamKind::Audio) continue;
        if (player::pipelineCodecName(st.codecName).empty()) continue;
        const int priority = player::audioCodecPriority(st.codecName);
        if (priority > bestPriority) {
            bestPriority = priority;
            audio = &st;
        }
    }
    if (audio) demux_.selectAudioStream(audio->index);

    player::LoadSpec spec;
    spec.videoCodec = player::pipelineCodecName(video->codecName);
    spec.width = video->width;
    spec.height = video->height;
    spec.fpsRate = video->fpsRate;
    spec.fpsScale = video->fpsScale;
    spec.audioCodec = audio ? player::pipelineCodecName(audio->codecName) : "";
    spec.needAudio = audio != nullptr && !spec.audioCodec.empty();
    spec.ptsToDecodeNs = request.startPositionNs;
    std::string loadError;
    if (!pipeline_ || !pipeline_->load(spec, loadError)) {
        error = "pipeline load failed: " + loadError;
        fail(error);
        return false;
    }
    pipelineLoaded_ = true;
    snapshot_.state = SessionState::Ready;
    snapshot_.videoStream = video->index;
    snapshot_.audioStream = audio ? audio->index : -1;
    snapshot_.positionNs = request.startPositionNs;
    snapshot_.durationNs = video->durationNs;
    return true;
}

bool PlayerSession::play() {
    if (!pipelineLoaded_ || !pipeline_ || !pipeline_->play()) return false;
    snapshot_.state = SessionState::Playing;
    return true;
}

bool PlayerSession::pause() {
    if (!pipelineLoaded_ || !pipeline_ || !pipeline_->pause()) return false;
    snapshot_.state = SessionState::Paused;
    return true;
}

bool PlayerSession::seekToNs(int64_t targetNs) {
    if (!pipelineLoaded_ || !pipeline_) return false;
    if (!demux_.seekToNs(targetNs)) {
        fail("demux seek failed");
        return false;
    }
    if (!pipeline_->flush()) {
        fail("pipeline flush failed");
        return false;
    }
    pipeline_->armSeek();
    snapshot_.positionNs = targetNs;
    return true;
}

bool PlayerSession::stop(std::string& error) {
    if (!pipelineLoaded_ || !pipeline_) {
        snapshot_.state = SessionState::Stopped;
        return true;
    }
    const bool unloaded = pipeline_->unload(1500, error);
    pipelineLoaded_ = false;
    snapshot_.state = unloaded ? SessionState::Stopped : SessionState::Failed;
    if (!unloaded) snapshot_.error = "unload failed: " + error;
    return unloaded;
}

} // namespace media
