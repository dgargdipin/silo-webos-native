#pragma once

#include <algorithm>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include "packet_ledger.hpp"
#include "virtual_clock.hpp"

#include "player/pipeline_adapter.hpp"

namespace testsupport {

// Firmware double for player::PipelineAdapter. It owns no thread and invents
// nothing: every callback is scripted by the test, so "no frame" means no
// frame was ever raised and an EOS request stays pending until the script
// delivers a completion. Callback accounting runs through the production
// CallbackDispatch/EosTracker, so the double cannot pass a test that the real
// adapter's generation/request identity rules would fail.
// ABI results and the callbacks the firmware raises FROM INSIDE a call. This
// lives at namespace scope (not nested) so the constructor can default it:
// GCC refuses a nested aggregate's default member initializers in a default
// argument of the enclosing class.
struct ScriptedPipelineBehavior {
    bool loadOk = true;
    bool playOk = true;
    bool pauseOk = true;
    bool eosOk = true;
    bool unloadOk = true;
    bool flushOk = true;
    bool seekSetupOk = true; // setTimeToDecode + sendSegmentEvent
    bool hdrOk = true;
    // Inline deliveries. LOADCOMPLETED inside load() is what owns the initial
    // Play in production; UNLOADCOMPLETED is normally synchronous, and 0 models
    // the timeout case (the completion never arrives).
    int inlineLoadCompleted = 0;
    int inlineUnloadCompleted = 1;
    int inlineEndOfStreams = 0; // ENDOFSTREAM deliveries inside pushEos()
    bool playingBeforePlayReturns = false; // PLAYING inside play()
    // Feed responses. BufferFull is retryable by contract: the same packet
    // stays the head, so the ledger accounts a refused attempt, not a different
    // packet.
    int refuseVideoFeeds = 0; // -1 = refuse every video feed
    int failFeedAt = -1;      // 0-based submission that returns Error
    // Modelling only: a pipeline that publishes a frame per accepted video
    // packet. Default off -- an accepted Feed never becomes a frame.
    bool framePerAcceptedVideo = false;
    // An in-place audio codec change (a track switch). False models firmware
    // that refuses the change, which refuses the switch before it moves.
    bool audioCodecSwitchOk = true;
};

// Firmware double for player::PipelineAdapter. It owns no thread and invents
// nothing: every callback is scripted by the test, so "no frame" means no
// frame was ever raised and an EOS request stays pending until the script
// delivers a completion. Callback accounting runs through the production
// CallbackDispatch/EosTracker, so the double cannot pass a test that the real
// adapter's generation/request identity rules would fail.
class ScriptedPipeline final : public player::PipelineAdapter {
public:

    // One scripted firmware callback. It carries the Load registration current
    // at scheduling time, so delivering it after a reload makes it stale by
    // identity, exactly like a late firmware callback.
    struct ScriptedCallback {
        int64_t dueNs = 0;
        int copies = 1; // 0 = missing (never delivered), >1 = duplicated
        player::CallbackEvent event = player::CallbackEvent::FrameReady;
        int64_t numValue = 0; // FrameReady PTS, DroppedFrame count
        std::string text;     // IntError/StrError text
    };

    ScriptedPipeline(VirtualClock& clock, ScriptedPipelineBehavior behavior = {})
        : clock_(clock), behavior_(behavior) {}

    // ---- Scripted firmware callbacks ----
    void schedule(const ScriptedCallback& callback);
    // Deliver every callback due at the clock's instant, in deadline order.
    // Returns how many firmware callbacks were actually raised.
    std::size_t deliverDue() { return deliver([this](const VirtualClock::Due& due) {
        return due.dueNs <= clock_.nowNs();
    }); }
    std::size_t droppedCallbacks() const { return droppedCallbacks_; }

    // ---- player::PipelineAdapter ----
    bool load(const player::LoadSpec& spec, std::string& error) override;
    player::FeedResult feed(const player::Packet& packet) override;
    bool unload(int timeoutMs, std::string& error) override;
    bool flush() override;
    bool play() override;
    bool pause() override;
    bool pushEos() override;
    bool setTimeToDecode(int64_t ptsNs) override;
    void armSeek() override;
    bool sendSegmentEvent() override;
    bool setHdrInfo(const std::string& payloadJson) override;
    bool changeAudioCodec(const std::string& codecName, const std::string& optInfoJson) override;
    player::PipelineStats stats() const override;

    // ---- Evidence the stats snapshot cannot express ----
    const PacketLedger& ledger() const { return ledger_; }
    // Registration identity of the current Load (0 before the first load).
    uint64_t callbackContext() const;
    int plays() const { return plays_; }
    // Codec the pipeline was switched to in place, in order (an audio switch).
    const std::vector<std::string>& audioCodecChanges() const { return audioCodecChanges_; }
    // PLAYING was raised from inside play() while Play() was not yet accepted.
    bool inlinePlayingBeforeAcceptance() const { return inlinePlayingBeforeAcceptance_; }

private:
    struct Scheduled {
        ScriptedCallback callback;
        VirtualClock::Due due;
        uint64_t context = 0; // registration the firmware queued it for
    };

    player::CallbackDispatch::State state();
    void raise(uint64_t context, player::CallbackEvent event, int64_t numValue,
               const std::string& text);
    void applySeekSequence(int64_t ptsNs);
    template <typename Pred>
    std::size_t deliver(Pred due);
    static const char* eventName(player::CallbackEvent event);

    VirtualClock& clock_;
    ScriptedPipelineBehavior behavior_;
    mutable std::mutex mutex_;
    player::PipelineStats stats_;
    player::EosTracker eos_;
    player::SeekSetup seek_;
    player::CallbackGap frameGap_;
    uint64_t eventSeq_ = 0;
    bool playOk_ = false;
    bool playFailed_ = false;
    std::string pendingHdr_;
    uint64_t context_ = 0; // registration identity of the current Load

    // Test-thread bookkeeping (the double is single-threaded by design).
    PacketLedger ledger_;
    std::vector<Scheduled> queue_;
    uint64_t nextOrdinal_ = 0;
    std::size_t droppedCallbacks_ = 0;
    int refusedVideoFeeds_ = 0;
    int plays_ = 0;
    bool inlinePlayingBeforeAcceptance_ = false;
    std::vector<std::string> audioCodecChanges_;
};

inline player::CallbackDispatch::State ScriptedPipeline::state() {
    return player::CallbackDispatch::State{mutex_,    stats_,  eos_,          seek_, frameGap_,
                                           eventSeq_, playOk_, playFailed_,   pendingHdr_};
}

inline const char* ScriptedPipeline::eventName(player::CallbackEvent event) {
    switch (event) {
        case player::CallbackEvent::FrameReady: return "FRAMEREADY";
        case player::CallbackEvent::LoadCompleted: return "LOADCOMPLETED";
        case player::CallbackEvent::UnloadCompleted: return "UNLOADCOMPLETED";
        case player::CallbackEvent::EndOfStream: return "ENDOFSTREAM";
        case player::CallbackEvent::Playing: return "PLAYING";
        case player::CallbackEvent::Paused: return "PAUSED";
        case player::CallbackEvent::BufferFull: return "BUFFERFULL";
        case player::CallbackEvent::DroppedFrame: return "DROPPED_FRAME";
        case player::CallbackEvent::IntError: return "INT_ERROR";
        case player::CallbackEvent::StrError: return "STR_ERROR";
        case player::CallbackEvent::Other: return "OTHER";
    }
    return "OTHER";
}

inline void ScriptedPipeline::raise(uint64_t context, player::CallbackEvent event,
                                    int64_t numValue, const std::string& text) {
    player::CallbackDispatch dispatch(state());
    const player::CallbackDispatch::Actions actions = dispatch.onEvent(
        context, event, static_cast<int>(event), eventName(event), numValue, text, clock_.nowMs());
    if (actions.stale) return;
    // LOADCOMPLETED owns the initial Play (production wiring). Dispatch only
    // asks while Play() was never accepted, so a duplicate completion cannot
    // play twice; play() itself commits the result.
    if (actions.wantPlay) play();
}

inline void ScriptedPipeline::schedule(const ScriptedCallback& callback) {
    std::lock_guard<std::mutex> lock(mutex_);
    Scheduled scheduled;
    scheduled.callback = callback;
    scheduled.due = VirtualClock::Due{callback.dueNs, ++nextOrdinal_};
    scheduled.context = context_;
    queue_.push_back(std::move(scheduled));
}

template <typename Pred>
std::size_t ScriptedPipeline::deliver(Pred due) {
    std::vector<Scheduled> batch;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto it = queue_.begin(); it != queue_.end();) {
            if (due(it->due)) {
                batch.push_back(std::move(*it));
                it = queue_.erase(it);
            } else {
                ++it;
            }
        }
    }
    std::sort(batch.begin(), batch.end(),
              [](const Scheduled& a, const Scheduled& b) { return a.due < b.due; });
    std::size_t raised = 0;
    for (const Scheduled& item : batch) {
        if (item.callback.copies <= 0) { // missing callback: consumed, never raised
            ++droppedCallbacks_;
            continue;
        }
        for (int copy = 0; copy < item.callback.copies; ++copy) {
            raise(item.context, item.callback.event, item.callback.numValue, item.callback.text);
            ++raised;
        }
    }
    return raised;
}

inline uint64_t ScriptedPipeline::callbackContext() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return context_;
}

inline player::PipelineStats ScriptedPipeline::stats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return stats_;
}

inline bool ScriptedPipeline::load(const player::LoadSpec& spec, std::string& error) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        // A reload must not inherit readiness (production rule): the previous
        // unload may have timed out, and its late callback is now stale.
        stats_.loaded = false;
        stats_.playing = false;
        stats_.playingObserved = false;
        stats_.hasPresentationPts = false;
        stats_.presentationPtsNs = -1;
        playOk_ = false;
        playFailed_ = false;
        stats_.startupFailed = false;
        stats_.playAccepted = false;
        // A Load is a new generation AND a new callback registration: every
        // EOS request of the previous one is fenced out by identity.
        stats_.generation++;
        // A reload reserves its own single initial Play: the previous Load's
        // reservation is not this generation's (production: StarfishPipeline::
        // load resets both), so this Load's LOADCOMPLETED is not a duplicate.
        stats_.playRequests = 0;
        stats_.initialPlayPending = false;
        context_ = stats_.generation;
        eos_.reset(stats_.generation);
        eos_.setCallbackContext(context_);
        seek_.onLoad();
        player::publishEosStats(stats_, eos_);
    }
    if (!behavior_.loadOk) {
        error = "scripted Load refused";
        std::lock_guard<std::mutex> lock(mutex_);
        stats_.lastError = error;
        if (stats_.firstError.empty()) stats_.firstError = error;
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stats_.loads++;
        stats_.lastEvent = "load-sent";
    }
    for (int delivered = 0; delivered < behavior_.inlineLoadCompleted; ++delivered)
        raise(callbackContext(), player::CallbackEvent::LoadCompleted, 0, "");
    return true;
}

inline player::FeedResult ScriptedPipeline::feed(const player::Packet& packet) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (playFailed_) {
            stats_.feedErrors++;
            stats_.lastError = "feed after a refused Play";
            if (stats_.firstError.empty()) stats_.firstError = stats_.lastError;
            ledger_.recordSubmit(packet, FeedOutcome::Failed, clock_.nowNs());
            return player::FeedResult::Error;
        }
        // Kodi feeds only once the pipeline is playing: the retained head stays
        // the head, so a retry is the same packet, never a new one.
        if (!(playOk_ && stats_.playing)) {
            stats_.feedBufferFull++;
            stats_.lastEvent = "feed-buffer-full";
            ledger_.recordSubmit(packet, FeedOutcome::Refused, clock_.nowNs());
            return player::FeedResult::BufferFull;
        }
        const bool refuseVideo =
            packet.kind == player::StreamKind::Video &&
            (behavior_.refuseVideoFeeds < 0 || refusedVideoFeeds_ < behavior_.refuseVideoFeeds);
        if (refuseVideo) {
            ++refusedVideoFeeds_;
            stats_.feedBufferFull++;
            stats_.lastEvent = "feed-buffer-full";
            ledger_.recordSubmit(packet, FeedOutcome::Refused, clock_.nowNs());
            return player::FeedResult::BufferFull;
        }
        if (behavior_.failFeedAt >= 0 &&
            static_cast<int>(ledger_.counts().submissions) == behavior_.failFeedAt) {
            stats_.feedErrors++;
            stats_.lastError = "feed failed (scripted)";
            if (stats_.firstError.empty()) stats_.firstError = stats_.lastError;
            ledger_.recordSubmit(packet, FeedOutcome::Failed, clock_.nowNs());
            return player::FeedResult::Error;
        }
    }
    // A flush+armSeek seek lands on the first post-flush video packet, after
    // setTimeToDecode + segmentEvent (production order).
    if (packet.kind == player::StreamKind::Video &&
        seek_.onVideoFeed() == player::SeekSetup::Action::ApplySequence)
        applySeekSequence(packet.feedPtsNs());
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stats_.feedOk++;
        if (packet.kind == player::StreamKind::Video) {
            stats_.fedVideoPackets++;
            stats_.fedVideoBytes += packet.size();
            stats_.lastFedVideoPtsNs = packet.feedPtsNs();
            stats_.hasLastFedVideoPts = true;
        } else if (packet.kind == player::StreamKind::Audio) {
            stats_.fedAudioPackets++;
            stats_.fedAudioBytes += packet.size();
            stats_.lastFedAudioPtsNs = packet.feedPtsNs();
            stats_.hasLastFedAudioPts = true;
        }
        stats_.lastEvent = "feed-ok";
        ledger_.recordSubmit(packet, FeedOutcome::Accepted, clock_.nowNs());
    }
    if (behavior_.framePerAcceptedVideo && packet.kind == player::StreamKind::Video)
        raise(callbackContext(), player::CallbackEvent::FrameReady, packet.feedPtsNs(), "");
    return player::FeedResult::Ok;
}

inline bool ScriptedPipeline::unload(int timeoutMs, std::string& error) {
    (void)timeoutMs; // the double delivers or drops the completion synchronously
    std::string refusal;
    std::string timeout;
    uint64_t completedBefore = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!behavior_.unloadOk) {
            refusal = "scripted Unload refused";
            stats_.lastError = refusal;
            if (stats_.firstError.empty()) stats_.firstError = refusal;
        } else {
            stats_.unloads++;
            completedBefore = stats_.unloadCompleted;
        }
    }
    if (!refusal.empty()) {
        error = refusal;
        return false;
    }
    for (int delivered = 0; delivered < behavior_.inlineUnloadCompleted; ++delivered)
        raise(callbackContext(), player::CallbackEvent::UnloadCompleted, 0, "");
    // Production reports only the completion it observed, never the ABI return.
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stats_.unloadCompleted > completedBefore) return true;
        timeout = "timeout waiting for UNLOADCOMPLETED";
        stats_.lastError = timeout;
        if (stats_.firstError.empty()) stats_.firstError = timeout;
    }
    error = timeout;
    return false;
}

inline bool ScriptedPipeline::changeAudioCodec(const std::string& codecName,
                                              const std::string& optInfoJson) {
    (void)optInfoJson;
    std::lock_guard<std::mutex> lock(mutex_);
    if (!behavior_.audioCodecSwitchOk) {
        stats_.lastError = "scripted audio codec switch failed";
        if (stats_.firstError.empty()) stats_.firstError = stats_.lastError;
        return false;
    }
    audioCodecChanges_.push_back(codecName);
    return true;
}

inline bool ScriptedPipeline::flush() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!behavior_.flushOk) {
            stats_.lastError = "scripted flush failed";
            if (stats_.firstError.empty()) stats_.firstError = stats_.lastError;
            return false;
        }
        // A flush starts a new segment generation: every older EOS request is
        // fenced, while the callback registration (one per Load) is unchanged.
        stats_.generation++;
        stats_.hasPresentationPts = false;
        stats_.presentationPtsNs = -1;
        eos_.reset(stats_.generation);
        seek_.onFlush();
        player::publishEosStats(stats_, eos_);
        stats_.lastEvent = "flush";
    }
    return true;
}

inline bool ScriptedPipeline::play() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ++plays_;
    }
    const uint64_t context = callbackContext();
    if (behavior_.playingBeforePlayReturns) {
        // The TV reports PLAYING from inside Play(), before the call returned.
        raise(context, player::CallbackEvent::Playing, 0, "");
        std::lock_guard<std::mutex> lock(mutex_);
        inlinePlayingBeforeAcceptance_ = !stats_.playAccepted;
    }
    const bool ok = behavior_.playOk;
    player::CallbackDispatch dispatch(state());
    dispatch.commitPlay(context, ok);
    return ok;
}

inline bool ScriptedPipeline::pause() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!behavior_.pauseOk) {
            stats_.lastError = "scripted Pause failed";
            if (stats_.firstError.empty()) stats_.firstError = stats_.lastError;
            return false;
        }
    }
    // Only the PAUSED callback clears playing: the ABI return is not transport.
    return true;
}

inline bool ScriptedPipeline::pushEos() {
    uint64_t requestId = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        // Reserve BEFORE the ABI call: a synchronous completion inside the call
        // must settle this request, not a later one.
        requestId = eos_.request();
        if (requestId != 0) stats_.eosAbiCalls++;
        player::publishEosStats(stats_, eos_);
        if (requestId == 0) stats_.lastEvent = "eos-rearm-blocked";
    }
    if (requestId == 0) return false; // a fence refusal never reaches the firmware
    const uint64_t context = callbackContext();
    for (int delivered = 0; delivered < behavior_.inlineEndOfStreams; ++delivered)
        raise(context, player::CallbackEvent::EndOfStream, 0, "");
    {
        std::lock_guard<std::mutex> lock(mutex_);
        // A synchronous completion during the call wins over a false return.
        if (eos_.completed() == requestId && eos_.pending() == 0) return true;
        if (!behavior_.eosOk) {
            eos_.cancel(requestId);
            player::publishEosStats(stats_, eos_);
            stats_.lastError = "scripted pushEOS failed";
            if (stats_.firstError.empty()) stats_.firstError = stats_.lastError;
            return false;
        }
    }
    return true;
}

inline bool ScriptedPipeline::setTimeToDecode(int64_t ptsNs) {
    std::lock_guard<std::mutex> lock(mutex_);
    (void)ptsNs; // setup only: the double publishes no presentation from it
    stats_.lastEvent = "setTimeToDecode";
    return behavior_.seekSetupOk;
}

inline void ScriptedPipeline::armSeek() { seek_.arm(); }

inline bool ScriptedPipeline::sendSegmentEvent() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!behavior_.seekSetupOk) {
        stats_.lastError = "scripted sendSegmentEvent failed";
        if (stats_.firstError.empty()) stats_.firstError = stats_.lastError;
        return false;
    }
    stats_.startSegmentAccepted++;
    return true;
}

inline void ScriptedPipeline::applySeekSequence(int64_t ptsNs) {
    const bool decodeOk = setTimeToDecode(ptsNs);
    const bool segmentOk = sendSegmentEvent();
    seek_.onSequenceResult(decodeOk, segmentOk, false);
    std::lock_guard<std::mutex> lock(mutex_);
    stats_.seeksApplied++;
    if (decodeOk && segmentOk) {
        stats_.seekOkCount++;
        stats_.lastEvent = "seek-applied";
    } else {
        stats_.lastError = "seek setup failed (scripted)";
        if (stats_.firstError.empty()) stats_.firstError = stats_.lastError;
        stats_.lastEvent = "seek-failed";
    }
}

inline bool ScriptedPipeline::setHdrInfo(const std::string& payloadJson) {
    (void)payloadJson;
    std::lock_guard<std::mutex> lock(mutex_);
    stats_.hdrInfoSent++;
    if (!behavior_.hdrOk) {
        stats_.lastError = "scripted setHdrInfo failed";
        if (stats_.firstError.empty()) stats_.firstError = stats_.lastError;
        return false;
    }
    stats_.hdrInfoOk++;
    stats_.lastEvent = "hdrInfo-ok";
    return true;
}

} // namespace testsupport
