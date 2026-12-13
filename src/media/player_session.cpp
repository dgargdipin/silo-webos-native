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
    sched_.onSeek(); // first play starts a fresh feed segment
    started_ = true;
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
    sched_.onSeek();
    videoQ_.clear();
    audioQ_.clear();
    started_ = true;
    eofSeen_ = false;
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

namespace {

// Bounded reads per pump: enough to keep both queues fed without turning a
// frame into an unbounded demux burst.
constexpr int kMaxReadsPerPump = 32;

} // namespace

bool PlayerSession::pump(int64_t nowNs) {
    if (!pipelineLoaded_ || !pipeline_) return false;
    const auto infos = demux_.streams();
    (void)infos;
    int reads = 0;
    while (reads < kMaxReadsPerPump && !eofSeen_) {
        // Stop reading while either queue is at its byte cap; the scheduler
        // is the authority on how much lead to keep.
        if (videoQ_.size() >= videoQ_.limits().maxPackets ||
            audioQ_.size() >= audioQ_.limits().maxPackets)
            break;
        player::Packet pkt;
        if (!demux_.readNext(pkt)) {
            eofSeen_ = demux_.eof();
            break;
        }
        ++reads;
        player::PacketQueue& q = pkt.kind == player::StreamKind::Audio ? audioQ_ : videoQ_;
        q.push(std::move(pkt)); // queue-rejected packets are re-read next call
    }

    const player::FeedPumpResult r = sched_.pump(
        nowNs, videoQ_, audioQ_,
        [this](player::FeedChoice, const player::Packet& p) -> player::FeedOutcome {
            const player::FeedResult res = pipeline_->feed(p);
            player::FeedOutcome out;
            if (res == player::FeedResult::Ok) {
                out.attempt = player::FeedAttempt::Accepted;
                // Feed() returns after the packet is submitted, so the
                // elapsed time is unknown here; the scheduler's per-wake
                // attempt cap still bounds the work.
            } else if (res == player::FeedResult::BufferFull) {
                out.attempt = player::FeedAttempt::Refused;
            } else {
                out.attempt = player::FeedAttempt::Failed;
            }
            return out;
        });
    // Pipeline-reported presentation paces the feed horizon; without it the
    // scheduler would stop at the lead target and starve.
    const player::PipelineStats st = pipeline_->stats();
    if (st.hasPresentationPts) sched_.onPresentation(st.presentationPtsNs);
    if (r.failed) {
        fail("pipeline rejected a packet");
        return false;
    }
    if (st.hasPresentationPts) snapshot_.positionNs = st.presentationPtsNs;
    // Done when the demuxer is drained and neither queue retains work.
    return !(eofSeen_ && videoQ_.empty() && audioQ_.empty());
}

int64_t PlayerSession::presentedNs() const {
    if (!sched_.hasAccepted(player::StreamKind::Video)) return -1;
    return sched_.lastAcceptedPtsNs(player::StreamKind::Video);
}

} // namespace media
