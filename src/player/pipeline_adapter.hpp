#pragma once

#include <cstdint>
#include <memory>
#include <deque>
#include <string>

#include "player/load_payload.hpp"
#include "player/packet_queue.hpp"

namespace player {

struct PipelineStats {
    uint64_t loads = 0;
    uint64_t unloads = 0;
    uint64_t loadCompleted = 0;
    uint64_t unloadCompleted = 0;
    uint64_t endOfStream = 0;
    uint64_t frameReady = 0;
    uint64_t bufferFullEvents = 0;
    uint64_t droppedFrames = 0;
    uint64_t errors = 0;
    uint64_t feedOk = 0;
    uint64_t feedBufferFull = 0;
    uint64_t feedErrors = 0;
    uint64_t fedVideoPackets = 0;
    uint64_t fedAudioPackets = 0;
    uint64_t startSegmentAccepted = 0; // sendSegmentEvent dispatch succeeded
    uint64_t seeksApplied = 0;
    uint64_t seekOkCount = 0;
    uint64_t hdrInfoSent = 0;
    uint64_t hdrInfoOk = 0;
    int maxResWidth = 0; // firmware getMaxVideoResolution(videoCodec) at load
    int maxResHeight = 0;
    int maxResFps = 0;
    bool maxResOk = false;
    int64_t presentationPtsNs = -1;
    int64_t lastFedVideoPtsNs = -1;
    int64_t lastFedAudioPtsNs = -1;
    std::string lastEvent;
    std::string lastError;
    bool loaded = false;
    bool startupFailed = false; // Play() was rejected for this Load
    bool eosSettled = false;     // an ENDOFSTREAM arrived after the last accepted pushEos
    // Last raw Starfish callbacks (bounded), for on-TV debugging.
    std::deque<std::string> recentEvents;
    bool playing = false;
};

// JSON for debug /state.player (nlohmann, defined in pipeline_adapter.cpp).
std::string pipelineStatsJson(const PipelineStats& stats);

enum class FeedResult { Ok, BufferFull, Error };

// Starfish BUFFERSTREAM pipeline boundary. The Starfish implementation
// exists only on TARGET_WEBOS (src/player/starfish_pipeline.cpp);
// host/tests use stats/payload code paths only.
class PipelineAdapter {
public:
    virtual ~PipelineAdapter() = default;
    virtual bool load(const LoadSpec& spec, std::string& error) = 0;
    virtual FeedResult feed(const Packet& packet) = 0;
    // Blocks up to timeoutMs for UNLOADCOMPLETED; false on timeout.
    virtual bool unload(int timeoutMs, std::string& error) = 0;
    virtual bool flush() = 0;
    virtual bool play() = 0;
    virtual bool pause() = 0;
    virtual bool pushEos() = 0;
    virtual bool setTimeToDecode(int64_t ptsNs) { (void)ptsNs; return false; }
    // Arm the post-flush seek sequence (applied on first video feed).
    virtual void armSeek() {}
    virtual bool sendSegmentEvent() { return false; }
    virtual bool setHdrInfo(const std::string& payloadJson) { (void)payloadJson; return false; }
    // No-restart audio codec switch (webOS >= 6). Default: unsupported.
    virtual bool changeAudioCodec(const std::string& codecName, const std::string& optInfoJson) {
        (void)codecName; (void)optInfoJson;
        return false;
    }
    virtual PipelineStats stats() const = 0;
};

#ifdef TARGET_WEBOS
std::unique_ptr<PipelineAdapter> makeStarfishPipeline();
#endif

} // namespace player
