#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include "media/media_source.hpp"
#include "player/demuxer.hpp"
#include "player/packet_queue.hpp"
#include "player/pipeline_adapter.hpp"

namespace media {

enum class SessionState { Idle, Ready, Playing, Paused, Stopped, Failed };

struct SessionSnapshot {
    SessionState state = SessionState::Idle;
    std::string error;
    int videoStream = -1;
    int audioStream = -1;
    int64_t positionNs = 0;
    int64_t durationNs = 0;
};

// Owns one playback attempt: resolve a source, open the demuxer, select one
// video and one audio stream, load the pipeline, and expose transport
// commands with an immutable snapshot. Host tests inject a fake
// PipelineAdapter; the device injects the Starfish adapter.
class PlayerSession {
public:
    PlayerSession(player::Demuxer& demux, std::unique_ptr<player::PipelineAdapter> pipeline);
    ~PlayerSession();
    PlayerSession(const PlayerSession&) = delete;
    PlayerSession& operator=(const PlayerSession&) = delete;

    bool open(const PlaybackRequest& request, std::string& error);
    bool play();
    bool pause();
    bool seekToNs(int64_t targetNs);
    bool stop(std::string& error);
    // Frame-loop service: read a bounded number of packets from the demuxer
    // and feed them through the existing FeedScheduler (lead targets, decode
    // order, per-stream BufferFull backoff). Returns true while the session
    // still wants another call; false once playing has ended.
    bool pump(int64_t nowNs);
    // Presentation time of the last packet the pipeline accepted (-1 before
    // any) - the only position this layer can observe honestly.
    int64_t presentedNs() const;
    const SessionSnapshot& snapshot() const { return snapshot_; }

private:
    void fail(const std::string& why);
    player::Demuxer& demux_;
    std::unique_ptr<player::PipelineAdapter> pipeline_;
    SessionSnapshot snapshot_;
    bool pipelineLoaded_ = false;
    player::FeedScheduler sched_;
    player::PacketQueue videoQ_;
    player::PacketQueue audioQ_;
    bool started_ = false;
    bool eofSeen_ = false;
};

} // namespace media
