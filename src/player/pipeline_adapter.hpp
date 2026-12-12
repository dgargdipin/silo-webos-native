#pragma once

#include <cstdint>
#include <memory>
#include <deque>
#include <string>

#include "player/load_payload.hpp"
#include "player/packet_queue.hpp"

namespace player {

// One bounded callback event for the typed schema group (memo §5): the
// flat recentEvents strings stay for compatibility, these carry the
// structured facts.
struct PipelineEvent {
    uint64_t seq = 0;
    int64_t timestampMs = 0; // steady_clock, monotonic
    uint64_t generation = 0;
    std::string type;
    int64_t numValue = 0;
    std::string text; // bounded, sanitized UTF-8
};

struct PipelineStats {
    uint64_t loads = 0;
    uint64_t unloads = 0;
    uint64_t generation = 0; // load/segment generation (flushed on seek)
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
    uint64_t fedVideoBytes = 0;
    uint64_t fedAudioBytes = 0;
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
    std::string firstError; // first recorded error survives later overwrites
    bool loaded = false;
    bool startupFailed = false; // Play() was rejected for this Load
    bool playAccepted = false;  // Play() itself succeeded for this Load
    bool eosSettled = false;     // an ENDOFSTREAM arrived after the last accepted pushEos
    uint64_t eosRequested = 0;
    uint64_t eosCompleted = 0;
    // Last raw Starfish callbacks (bounded), for on-TV debugging.
    std::deque<std::string> recentEvents;
    std::deque<PipelineEvent> recentEventRecords;
    bool playing = false;
};

// JSON for debug /state.player (nlohmann, defined in pipeline_adapter.cpp).
// Never throws on invalid UTF-8 in recorded callback text (replaced).
std::string pipelineStatsJson(const PipelineStats& stats);

// Bounded, valid-UTF-8 copy of untrusted firmware/callback text: invalid
// sequences become U+FFFD and truncation never splits a sequence, so the
// debug JSON serializer cannot throw on a truncated callback.
std::string sanitizeUtf8(const char* data, size_t size, size_t maxBytes);
inline std::string sanitizeUtf8(const std::string& text, size_t maxBytes) {
    return sanitizeUtf8(text.data(), text.size(), maxBytes);
}

// EOS request/callback bookkeeping. The firmware ENDOFSTREAM callback
// carries no request id, so an adapter can only attribute it to the request
// that was already reserved before the ABI call. Generation fencing rejects
// callbacks with no pending request: a late prior-segment EOS or a duplicate
// cannot settle a request made after a load/flush reset. (A callback racing
// between reservation and ABI return remains indistinguishable -- no id.)
class EosTracker {
public:
    // Reserve a request before the ABI call; returns its id.
    uint64_t request() {
        settled_ = false;
        pending_ = ++requested_;
        return pending_;
    }
    // A callback settles only the reserved request, exactly once.
    bool onCallback() {
        if (pending_ == 0) return false; // stale prior-segment or duplicate
        completed_ = pending_;
        pending_ = 0;
        settled_ = true;
        return true;
    }
    // Drop only our own request (pushEOS reported failure after the call).
    void cancel(uint64_t id) {
        if (pending_ == id) pending_ = 0;
    }
    // Load/flush: fence every older generation. Settled evidence is NOT
    // cleared here on unload -- the caller decides (see unload path).
    void reset() {
        pending_ = 0;
        settled_ = false;
        ++generation_;
    }

    uint64_t requested() const { return requested_; }
    uint64_t completed() const { return completed_; }
    uint64_t pending() const { return pending_; }
    uint64_t generation() const { return generation_; }
    bool settled() const { return settled_; }

private:
    uint64_t generation_ = 0;
    uint64_t requested_ = 0;
    uint64_t completed_ = 0;
    uint64_t pending_ = 0;
    bool settled_ = false;
};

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
