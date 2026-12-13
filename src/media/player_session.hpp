#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include "media/media_source.hpp"
#include "player/demuxer.hpp"
#include "player/playback_core.hpp"
#include "player/pipeline_adapter.hpp"

namespace media {

enum class SessionState { Idle, Ready, Playing, Paused, Stopped, Failed };

struct SessionSnapshot {
    SessionState state = SessionState::Idle;
    std::string error;
    int videoStream = -1;
    int audioStream = -1;
    // Route decision the session stopped at. AudioChoiceRequired means the
    // file was opened but nothing is playing: the viewer picks a candidate.
    player::RouteDisposition disposition = player::RouteDisposition::Playable;
    std::vector<player::AudioCandidate> audioCandidates;
    // Observed presentation only: hasPosition is false until the pipeline
    // reports one. requestedPositionNs is what the caller asked for.
    bool hasPosition = false;
    int64_t positionNs = 0;
    int64_t requestedPositionNs = 0;
    int64_t durationNs = 0;
    bool firstFrameSeen = false;
    uint64_t fedVideo = 0, fedAudio = 0, skipped = 0, refused = 0;
};

// Owns one playback attempt: source resolution, demuxer open, route plan and
// the shared player::PlaybackCore (the same machinery the M1 harness proved
// on device). Everything this class reports comes from observed adapter
// evidence; refusals are errors, never successes.
class PlayerSession {
public:
    PlayerSession(player::Demuxer& demux, std::unique_ptr<player::PipelineAdapter> pipeline);
    ~PlayerSession();
    PlayerSession(const PlayerSession&) = delete;
    PlayerSession& operator=(const PlayerSession&) = delete;

    bool open(const PlaybackRequest& request, std::string& error);
    // Same open with an explicit audio track choice (the stream index of a
    // candidate). Required when open() stopped at AudioChoiceRequired; the
    // session never picks a track for the viewer.
    bool openWithAudio(const PlaybackRequest& request, int audioStreamIndex,
                       std::string& error);
    bool play();
    bool pause();
    bool seekToNs(int64_t targetNs);
    bool stop(std::string& error);
    // Frame-loop service (ingest + feed + lifecycle).
    bool tick(int64_t nowNs);
    const SessionSnapshot& snapshot() const { return snapshot_; }
    const player::RoutePlan& route() const { return route_; }

private:
    void fail(const std::string& why);
    void publish();

    player::Demuxer& demux_;
    std::unique_ptr<player::PipelineAdapter> pipeline_;
    std::unique_ptr<player::PlaybackCore> core_;
    player::RoutePlan route_;
    SessionSnapshot snapshot_;
    bool pipelineLoaded_ = false;
};

} // namespace media
