#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <deque>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>

#include <nlohmann/json.hpp>

#include "player/load_payload.hpp"
#include "player/packet_queue.hpp"

namespace player {

// HDR signalling is a route precondition, so its state is explicit instead of
// being inferred from setHdrInfo()'s return value: that call returns true when
// the payload was merely STORED for the next LOADCOMPLETED, and the firmware
// call behind it can still fail afterwards.
//  - NotRequested: the route declared no HDR metadata;
//  - Pending: the payload is stored, no firmware call has succeeded yet;
//  - Accepted: setHdrInfo() was accepted by the firmware for this Load;
//  - Failed: the firmware refused it. A required route must not feed or Play.
enum class HdrSignalling { NotRequested, Pending, Accepted, Failed };
// Feeding or playing now would start a picture the pipeline has not accepted.
inline bool hdrSignallingBlocks(HdrSignalling state) { return state == HdrSignalling::Pending; }
// The refusal is terminal for the attempt, before any packet is fed.
inline bool hdrSignallingFailed(HdrSignalling state) { return state == HdrSignalling::Failed; }
// The route's declaration is resolved: nothing was declared, or the firmware
// accepted the declaration.
inline bool hdrSignallingReady(HdrSignalling state) {
    return state == HdrSignalling::NotRequested || state == HdrSignalling::Accepted;
}
inline const char* hdrSignallingName(HdrSignalling state) {
    switch (state) {
        case HdrSignalling::NotRequested: return "notRequested";
        case HdrSignalling::Pending: return "pending";
        case HdrSignalling::Accepted: return "accepted";
        case HdrSignalling::Failed: return "failed";
    }
    return "notRequested";
}

// First-feed setup barrier (audit A9 §1). The scheduler may choose audio while
// video is absent or backed off, so audio must not reach the pipeline before
// the video segment setup (setTimeToDecode -> sendSegmentEvent) applied:
// feeding it there starts a segment the decoder has no timing for.
enum class VideoSetupGate {
    NotRequired, // the Load declared no video stream: nothing to wait for
    Pending,     // video setup has not applied yet
    Applied,     // the startup sequence applied: dependent audio may follow
    Failed,      // the decoder refused setup: audio is refused too, never fed
};
inline const char* videoSetupGateName(VideoSetupGate gate) {
    switch (gate) {
        case VideoSetupGate::NotRequired: return "notRequired";
        case VideoSetupGate::Pending: return "pending";
        case VideoSetupGate::Applied: return "applied";
        case VideoSetupGate::Failed: return "failed";
    }
    return "notRequired";
}

// Ordered startup evidence (audit A9 §1 item 6). Every startup fact is
// recorded in the order it happened with the pipeline generation and a
// monotonic millisecond timestamp, so "pipeline never observed playing after
// Play" is answered by ordered facts (which ABI call crossed the boundary,
// and when) instead of inferred counters. Bounded: the oldest entry is
// dropped, and the per-stream first feed facts are recorded once per Load.
class StartupTrace {
public:
    static constexpr size_t kMaxEntries = 24;

    struct Event {
        uint64_t seq = 0;
        int64_t timestampMs = 0;
        uint64_t generation = 0;
        std::string name;
        std::string detail;
    };

    // A new Load starts a new attempt: no ordering from the previous one
    // survives, and the first-feed facts are armed again.
    void clear() {
        entries_.clear();
        seq_ = 0;
        firstAttempt_[0] = firstAttempt_[1] = false;
        firstAccept_[0] = firstAccept_[1] = false;
        firstResponse_[0] = firstResponse_[1] = false;
    }
    void record(int64_t nowMs, uint64_t generation, std::string name,
                std::string detail = std::string()) {
        Event event;
        event.seq = ++seq_;
        event.timestampMs = nowMs;
        event.generation = generation;
        event.name = std::move(name);
        event.detail = std::move(detail);
        entries_.push_back(std::move(event));
        while (entries_.size() > kMaxEntries) entries_.pop_front();
    }
    // Whether the stream's first feed attempt / acceptance / reply still needs
    // recording, so the hot feed path builds its detail string only once.
    bool firstFeedPending(bool video, bool accepted) const {
        const size_t i = video ? 0 : 1;
        return accepted ? !firstAccept_[i] : !firstAttempt_[i];
    }
    bool firstFeedResponsePending(bool video) const {
        return !firstResponse_[video ? 0 : 1];
    }
    // First feed attempt and first accepted feed of a stream. A later packet of
    // the same stream is not a startup fact and would only evict the ordering
    // that matters.
    void recordFirstFeed(int64_t nowMs, uint64_t generation, bool video, bool accepted,
                         std::string detail) {
        const size_t i = video ? 0 : 1;
        if (accepted) {
            if (firstAccept_[i]) return;
            firstAccept_[i] = true;
            firstAttempt_[i] = true;
            record(nowMs, generation,
                   video ? "firstVideoFeedAccepted" : "firstAudioFeedAccepted", std::move(detail));
            return;
        }
        if (firstAttempt_[i]) return;
        firstAttempt_[i] = true;
        record(nowMs, generation, video ? "firstVideoFeedAttempt" : "firstAudioFeedAttempt",
               std::move(detail));
    }
    // The first raw Feed reply per stream: the reply that decided the attempt's
    // first packet ("BufferFull" here means the packet was retained, not fed).
    void recordFirstFeedResponse(int64_t nowMs, uint64_t generation, bool video,
                                 std::string response) {
        const size_t i = video ? 0 : 1;
        if (firstResponse_[i]) return;
        firstResponse_[i] = true;
        record(nowMs, generation, video ? "firstVideoFeedResponse" : "firstAudioFeedResponse",
               std::move(response));
    }
    const std::deque<Event>& entries() const { return entries_; }

private:
    std::deque<Event> entries_;
    uint64_t seq_ = 0;
    bool firstAttempt_[2] = {false, false};
    bool firstAccept_[2] = {false, false};
    bool firstResponse_[2] = {false, false};
};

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
    uint64_t fencedFrames = 0; // FRAMEREADY rejected by the seek fence (not progress)
    uint64_t staleCallbacks = 0; // callback from an older Load registration: rejected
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
    HdrSignalling hdrState = HdrSignalling::NotRequested;
    // Play is reserved once per Load generation: a duplicate LOADCOMPLETED
    // seen before the first Play committed used to request a second Play.
    uint64_t playRequests = 0;   // reservations for this Load (reset by load)
    uint64_t playDuplicates = 0; // LOADCOMPLETED ignored: Play was already reserved
    int maxResWidth = 0; // firmware getMaxVideoResolution(videoCodec) at load
    int maxResHeight = 0;
    int maxResFps = 0;
    bool maxResOk = false;
    int64_t presentationPtsNs = -1;
    bool hasPresentationPts = false; // explicit validity: a media PTS may be negative
    int64_t lastFedVideoPtsNs = -1;
    bool hasLastFedVideoPts = false; // explicit validity: -1 is a legal media PTS
    int64_t lastFedAudioPtsNs = -1;
    bool hasLastFedAudioPts = false;
    // Starfish getAudioBufferSize(total, used) telemetry (-1 = unknown).
    int audioBufferTotalBytes = -1;
    int audioBufferUsedBytes = -1;
    // Preserved non-FRAMEREADY firmware events (AUDIO_INFO, errors, state
    // updates) so high-rate FRAMEREADY ticks cannot evict startup audio facts.
    std::vector<PipelineEvent> startupEvents;
    // Largest gap between FRAMEREADY callbacks, timed when they arrive.
    int64_t maxCallbackGapMs = 0;
    std::string lastEvent;
    std::string lastError;
    std::string firstError; // first recorded error survives later overwrites
    std::string felProbeLoad;   // read-only GStreamer topology snapshot at LOADCOMPLETED
    std::string felProbeActive; // read-only GStreamer topology snapshot after first video feeds
    std::string dvFelState = "off"; // off | probing | active | fallback | failed
    std::string dvFelReason;
    uint64_t dvFelUnits = 0;
    uint64_t dvFelEnhanced = 0;
    uint64_t dvFelFallbackUnits = 0;
    std::string earcState = "off"; // off | waiting-attach | waiting-segment | waiting-passthrough | active | error
    std::string earcReason;
    uint64_t earcBuffers = 0;
    unsigned int earcConverterUid = 0;
    bool earcMixed = true;
    // Transport permission for elementary data (audit A9). Play acceptance
    // authorizes bounded decoder input; a PLAYING callback does not. Closed by
    // pause, teardown, failure and a replaced Load; reopened only by an
    // accepted resume Play.
    bool transportAllowsFeed = false;
    // The single readiness fact for decoder input: this Load admitted Play, the
    // transport permits feed, the route's HDR declaration is resolved and
    // nothing terminal happened. Never derived from callback observation.
    bool feedReady = false;
    // The first video setup (setTimeToDecode -> sendSegmentEvent) was refused:
    // terminal for the attempt, no packet is fed afterwards.
    bool setupFailed = false;
    bool unloading = false; // teardown started: no feed is admitted
    // First-feed setup barrier of the CURRENT generation. `videoSetupGeneration`
    // is the generation the decision was made for: a decision inherited from the
    // segment a flush left admits nothing (see audioFeedAdmission).
    VideoSetupGate videoSetup = VideoSetupGate::NotRequired;
    uint64_t videoSetupGeneration = 0;
    // A Play is reserved for this Load and not dispatched yet. An HDR-deferred
    // resolution keeps it, so a later callback dispatches that Play instead of
    // the attempt silently losing its only one.
    bool initialPlayPending = false;
    uint64_t playCalls = 0; // Play ABI invocations (initial Play and resume)
    StartupTrace startup;   // ordered startup facts of the current attempt
    bool loaded = false;
    bool startupFailed = false; // Play() was rejected for this Load
    // A resume accepted after Pause can precede the PAUSED callback.
    // Only the matching later PLAYING observation may reconcile that race.
    bool resumeAccepted = false;
    bool playAccepted = false;  // Play() itself succeeded for this Load
    bool playingObserved = false; // a PLAYING callback was seen (independent of Play())
    // Genuine PLAYING callbacks, cumulative. A resume baselines this count and
    // needs a later increment: the pre-pause callback is not evidence about the
    // resumed transport. Never reset by a load or flush -- a reset would move
    // the baseline of an in-flight resume.
    uint64_t playingCallbacks = 0;
    bool eosSettled = false;     // an ENDOFSTREAM arrived after the last accepted pushEos
    bool eosRearmBlocked = false; // prior-generation callback not quiesced yet
    bool eosHardFenced = false;   // a settled callback may still duplicate: teardown only
    uint64_t eosRequested = 0;
    uint64_t eosCompleted = 0;
    // pushEOS ABI invocations. A rearm refused by the EOS fence never reaches
    // the firmware, so it is not counted here (and not retried as an ABI call).
    uint64_t eosAbiCalls = 0;
    // Evidence is keyed by generation AND request id: a completion belongs to
    // the request that was reserved for it, in the generation that reserved it.
    uint64_t eosPending = 0;
    uint64_t eosPendingGeneration = 0;
    uint64_t eosSettledRequest = 0;
    uint64_t eosSettledGeneration = 0;
    uint64_t eosCallbacks = 0;
    uint64_t eosStaleRejected = 0;
    // Last raw Starfish callbacks (bounded), for on-TV debugging.
    std::deque<std::string> recentEvents;
    std::deque<PipelineEvent> recentEventRecords;
    // The old name for transportAllowsFeed, kept for readers that have not
    // migrated (the spike loop's admission checks loaded && playing). It is NOT
    // callback observation: delete it once its last reader consumes
    // transportAllowsFeed/feedReady.
    bool playing = false;
};

// Publish the derived readiness fact from the facts above. The caller holds the
// lock that guards the stats (the adapter's stats mutex), so this is where the
// one answer to "may this pipeline take data" is computed.
inline void publishFeedReadiness(PipelineStats& stats) {
    stats.feedReady = stats.loaded && stats.playAccepted && stats.transportAllowsFeed &&
                      hdrSignallingReady(stats.hdrState) && !stats.startupFailed &&
                      !stats.setupFailed && !stats.unloading;
    stats.playing = stats.transportAllowsFeed;
}

// Transport transitions: every writer of the feed permission goes through one
// of these, under the stats lock. None of them is reached from a callback that
// only reports observation.
// The initial Play ABI call returned: acceptance opens the transport for this
// Load, a refusal is terminal.
inline void onInitialPlayReturn(PipelineStats& stats, bool accepted) {
    stats.playAccepted = accepted;
    stats.resumeAccepted = false;
    stats.startupFailed = !accepted;
    stats.initialPlayPending = false;
    stats.transportAllowsFeed = accepted;
    publishFeedReadiness(stats);
}
// A resume Play ABI call returned: only its acceptance reopens a paused
// transport.
inline void onResumePlayReturn(PipelineStats& stats, bool accepted) {
    stats.resumeAccepted = accepted;
    stats.playAccepted = accepted;
    stats.transportAllowsFeed = accepted;
    publishFeedReadiness(stats);
}
inline void onTransportPause(PipelineStats& stats) {
    stats.resumeAccepted = false;
    stats.transportAllowsFeed = false;
    publishFeedReadiness(stats);
}
inline void onTransportTeardown(PipelineStats& stats) {
    stats.resumeAccepted = false;
    stats.transportAllowsFeed = false;
    publishFeedReadiness(stats);
}
// The route's required HDR declaration is established (Pending) BEFORE the Load
// ABI: a synchronous LOADCOMPLETED can arrive from inside Load() and must not
// admit Play before the adapter knows signalling is required. Must run under
// the stats lock.
inline void declareHdrBeforeLoad(PipelineStats& stats, std::string& pendingHdr,
                                 const std::string& payload) {
    pendingHdr.clear();
    if (payload.empty()) {
        stats.hdrState = HdrSignalling::NotRequested;
    } else {
        pendingHdr = payload;
        stats.hdrState = HdrSignalling::Pending;
    }
    publishFeedReadiness(stats);
}

// JSON for debug /state.player (nlohmann, defined in pipeline_adapter.cpp).
// Never throws on invalid UTF-8 in recorded callback text (replaced).
std::string pipelineStatsJson(const PipelineStats& stats);

// Inter-callback gap tracker: every callback is timestamped when it arrives
// (steady_clock ms), never inferred from a frame-loop sample of a counter,
// which measures observation latency instead of the callback itself.
class CallbackGap {
public:
    void observe(int64_t nowMs) {
        if (hasLast_) {
            const int64_t gapMs = nowMs - lastMs_;
            if (gapMs > maxMs_) maxMs_ = gapMs;
        }
        lastMs_ = nowMs;
        hasLast_ = true;
    }
    int64_t maxGapMs() const { return maxMs_; }

private:
    int64_t lastMs_ = 0;
    int64_t maxMs_ = 0;
    bool hasLast_ = false;
};

// Callback entry gate. Firmware callbacks dereference the adapter, so
// destruction must stop new entries and then wait for the callbacks that
// already entered (one may be blocked in Play()/setHdrInfo). The gate is
// shared with the callback contexts: a trampoline can check it without
// touching the adapter that is being destroyed.
class CallbackGate {
public:
    // True when the callback may run; a true return must be paired with
    // leave(). False once disable() was called (no leave() needed).
    bool enter() {
        active_.fetch_add(1);
        if (!enabled_.load()) {
            leave();
            return false;
        }
        return true;
    }
    void leave() {
        // Decrement under the same mutex drain() waits on: otherwise drain()
        // can observe active_ == 0 and return (destroying the gate) between
        // the decrement and this thread taking the lock to notify.
        std::lock_guard<std::mutex> lock(drainedMutex_);
        if (active_.fetch_sub(1) == 1) drainedCv_.notify_all();
    }
    // No callback may enter after this. Entered callbacks are unaffected.
    void disable() { enabled_.store(false); }
    // Blocks until every entered callback left. Call only after disable().
    void drain() {
        std::unique_lock<std::mutex> lock(drainedMutex_);
        drainedCv_.wait(lock, [&] { return active_.load() == 0; });
    }
    uint64_t active() const { return active_.load(); }

private:
    std::atomic<bool> enabled_{true};
    std::atomic<uint64_t> active_{0};
    std::mutex drainedMutex_;
    std::condition_variable drainedCv_;
};

// One callback registration per Load and the shared entry gate. Firmware keeps
// the context pointer passed to Load() and may call it after the adapter moved
// on, so a registration may only be freed once ITS OWN teardown was proven (an
// UNLOADCOMPLETED delivered for it): a later successful unload proves nothing
// about an earlier timed-out one. Registrations are main-thread owned; a
// trampoline acquires shared ownership through acquire() before touching one
// (proof, and reclaim once the adapter is gone).
//
// The context handed to the firmware is a monotonic TOKEN, not the registration
// address: a freed registration's address is reused by the next allocation, so
// a delayed callback from an old Load would acquire a newer registration. A
// token is never reused, so an old callback resolves to nothing.
class CallbackRegistry {
public:
    // Opaque callback identity carried through the firmware's void* context.
    // uintptr_t is the widest value that context can hold on the target
    // (32-bit ARM webOS): a load takes seconds, so wrapping is unreachable.
    using Token = uintptr_t;

    struct Registration {
        std::shared_ptr<CallbackGate> gate;
        uint64_t generation = 0;
        void* owner = nullptr; // opaque to the registry (the adapter)
        Token token = 0;       // never reused; the firmware context value
        std::atomic<bool> teardownProven{false};
        bool abandoned = false; // guarded by Store::mutex
    };

    CallbackRegistry() : gate_(std::make_shared<CallbackGate>()) {}
    // Anything still owned at destruction is abandoned like an adapter's
    // registrations: a late callback may still hold its raw context pointer.
    ~CallbackRegistry() {
        if (!registrations_.empty()) abandonUnproven();
    }

    // Every registration holds the gate too, so it outlives the adapter
    // exactly as long as an unproven registration does.
    std::shared_ptr<CallbackGate> gate() const { return gate_; }

    // Register the callback context of one successful Load; the returned
    // token is what the firmware must hand back to the trampoline.
    Token add(uint64_t generation, void* owner) {
        auto registration = std::make_shared<Registration>();
        registration->gate = gate_;
        registration->generation = generation;
        registration->owner = owner;
        Store& shared = store();
        std::lock_guard<std::mutex> lock(shared.mutex);
        registration->token = ++shared.nextToken;
        const Token token = registration->token;
        shared.live.emplace(token, registration);
        registrations_.push_back(std::move(registration));
        return token;
    }

    // From a trampoline: shared ownership of the registration the firmware's
    // context token names, or null once it was reclaimed. Never dereference
    // callback data before this returned a non-null owner: a concurrent late
    // teardown may erase the registration at any time.
    static std::shared_ptr<Registration> acquire(Token token) {
        Store& shared = store();
        std::lock_guard<std::mutex> lock(shared.mutex);
        auto it = shared.live.find(token);
        return it == shared.live.end() ? nullptr : it->second;
    }

    // From the registration's own trampoline: UNLOADCOMPLETED was delivered,
    // so no callback from it can remain.
    static void proveTeardown(Registration& registration) {
        registration.teardownProven.store(true);
    }

    // A trampoline that reached a disabled gate still processes a late
    // UNLOADCOMPLETED before being rejected: the proof belongs to this
    // registration, and once it is retained (adapter destroyed) the proof lets
    // the retained memory be reclaimed instead of leaking until exit. Nothing
    // is dispatched -- the adapter is gone or going. The caller must hold the
    // shared ownership from acquire(): after the erase below it keeps the
    // registration alive until it returns.
    static void onDisabledCallback(Registration& registration, bool unloadCompleted) {
        if (!unloadCompleted) return;
        Store& shared = store();
        std::lock_guard<std::mutex> lock(shared.mutex);
        registration.teardownProven.store(true);
        if (registration.abandoned) shared.live.erase(registration.token);
    }

    // Free every registration whose teardown is proven; unproven ones stay
    // owned. Call only with the gate drained (no callback in flight).
    size_t reclaimProven() {
        // Serialize with a late callback proving its registration: a proof
        // must not race the decision to free.
        Store& shared = store();
        std::lock_guard<std::mutex> lock(shared.mutex);
        size_t remaining = 0;
        for (auto it = registrations_.begin(); it != registrations_.end();) {
            if ((*it)->teardownProven.load()) {
                shared.live.erase((*it)->token);
                it = registrations_.erase(it);
            } else {
                ++it;
                ++remaining;
            }
        }
        return remaining;
    }

    // Adapter destruction: the unproven registrations stay in the process-wide
    // store, which outlives the adapter. A late trampoline may still acquire
    // one (only touching its live registration and the disabled gate), and a
    // late teardown proof reclaims it from there. Proven ones are freed.
    void abandonUnproven() {
        Store& shared = store();
        std::lock_guard<std::mutex> lock(shared.mutex);
        for (auto& registration : registrations_) {
            if (registration->teardownProven.load()) shared.live.erase(registration->token);
            else registration->abandoned = true;
        }
        registrations_.clear();
    }

    size_t size() const { return registrations_.size(); }
    size_t unproven() const {
        size_t count = 0;
        for (const auto& registration : registrations_)
            if (!registration->teardownProven.load()) ++count;
        return count;
    }

    // Registrations retained after their adapter was destroyed (tests).
    static size_t retainedSize() {
        Store& shared = store();
        std::lock_guard<std::mutex> lock(shared.mutex);
        size_t count = 0;
        for (const auto& entry : shared.live)
            if (entry.second->abandoned) ++count;
        return count;
    }

private:
    // Shared ownership of every live registration, keyed by the never-reused
    // token the firmware holds. Trampolines acquire from here under the mutex,
    // so a concurrent late teardown erasing a retained registration cannot
    // free it underneath a trampoline that is still copying its gate.
    struct Store {
        std::mutex mutex;
        Token nextToken = 0; // monotonic for the process lifetime
        std::unordered_map<Token, std::shared_ptr<Registration>> live;
    };
    static Store& store() {
        // Process lifetime on purpose: firmware callbacks may still run while
        // static destructors execute, so tearing the store down at exit could
        // free a registration a late callback is about to acquire. Leaking it
        // (the OS reclaims it at exit) keeps late callbacks safe by design.
        static Store* shared = new Store();
        return *shared;
    }

    std::shared_ptr<CallbackGate> gate_;
    std::deque<std::shared_ptr<Registration>> registrations_;
};

// Bounded, valid-UTF-8 copy of untrusted firmware/callback text: invalid
// sequences become U+FFFD and truncation never splits a sequence, so the
// debug JSON serializer cannot throw on a truncated callback.
std::string sanitizeUtf8(const char* data, size_t size, size_t maxBytes);
inline std::string sanitizeUtf8(const std::string& text, size_t maxBytes) {
    return sanitizeUtf8(text.data(), text.size(), maxBytes);
}

// EOS request/callback bookkeeping. The firmware ENDOFSTREAM callback
// carries no request id, so an adapter can only attribute it to the request
// that was already reserved before the ABI call, in the generation that
// reserved it. Every callback is therefore accounted as (generation, request):
//
//  - a callback with no reserved request is a stale prior-segment event or a
//    duplicate, and is rejected (never re-settles);
//  - reset() fences the next callback when the old generation had any EOS
//    activity. An unsettled in-flight request is consumed by that fence;
//  - while a request from the fenced generation is still owed, no frame or
//    segment event can prove it is gone: only its callback (or teardown) can;
//  - consuming that callback proves nothing either: a duplicate can follow,
//    so after a reset over an in-flight request rearming requires pipeline
//    teardown (an isolated callback context);
//  - a SETTLED callback can duplicate after the fact, and no callback can
//    prove it will not, so a post-settlement reset is hard-fenced too: only
//    pipeline teardown (unload) proves quiescence. Teardown proof survives
//    the reset, so the next load can rearm.
//  - teardown proof applies to EVERY reset branch: once unload proved no
//    callback remains, a consumed callback or its duplicate from before the
//    teardown must not hard-fence the next load.
//  - the callback registration context (one per Load) identifies the source:
//    a callback delivered for an older Load is rejected by identity, not
//    attributed by ordering.
//
// Residual limit, no request id in the event: a duplicate from the CURRENT
// context that arrives after quiescence was proven is indistinguishable from
// the genuine callback.
class EosTracker {
public:
    // Reserve a request before the ABI call; returns its id. Returns 0 while a
    // prior-generation callback has not quiesced, or when this generation
    // already settled one: a settled callback can duplicate and arming would
    // let the duplicate settle this request.
    uint64_t request() {
        if (!quiescent() || settled_) return 0;
        settled_ = false;
        pending_ = ++requested_;
        pendingGeneration_ = generation_;
        ++generationRequests_;
        return pending_;
    }
    // The registration context of the callback source (one per Load). A
    // callback delivered for an older Load carries that older context and is
    // rejected even after rearming: identity, not ordering.
    void setCallbackContext(uint64_t context) { context_ = context; }
    uint64_t callbackContext() const { return context_; }
    // True when the callback came from the current Load registration. An
    // adapter must check this before processing ANY event: an old
    // UNLOADCOMPLETED would otherwise clear a current pending EOS and satisfy
    // unload() with a teardown that belongs to a previous pipeline.
    bool acceptsContext(uint64_t context) const { return context == context_; }

    bool onCallback() { return onCallbackFrom(context_); }

    // A callback settles only the reserved request, exactly once. The first
    // callback after a soft fence is attributed to the prior generation and
    // discarded (the firmware delivers ENDOFSTREAM in order and the event
    // carries no request id, so this is the only attribution available).
    bool onCallbackFrom(uint64_t context) {
        ++callbacks_;
        if (context != context_) {
            // A callback from another Load's registration: it cannot belong to
            // this context, so it settles nothing here and says nothing about
            // this context's quiescence.
            ++staleRejected_;
            return false;
        }
        // A callback after teardown disproves its quiescence proof.
        teardownProven_ = false;
        if (fenced_) {
            fenced_ = false;
            callbackOwed_ = false;
            ++staleRejected_;
            return false;
        }
        ++generationCallbacks_;
        if (pending_ == 0) { // duplicate of an already settled request
            ++staleRejected_;
            return false;
        }
        completed_ = pending_;
        completedGeneration_ = generation_;
        pending_ = 0;
        settled_ = true;
        return true;
    }
    // Drop only our own request (pushEOS reported failure after the call).
    void cancel(uint64_t id) {
        if (pending_ == id) pending_ = 0;
    }
    // Load/flush: enter the caller's new generation (the same number the
    // session snapshot publishes) and fence every older callback. Settled
    // evidence is NOT cleared here on unload -- the caller decides.
    void reset(uint64_t generation) {
        // Teardown proved no callback from any prior generation remains, so
        // no earlier activity (settled, consumed or duplicated) fences this
        // one. The proof is consumed by this reset.
        if (!teardownProven_) {
            if (settled_) {
                // The settled callback may still duplicate and nothing but
                // teardown can prove otherwise.
                hardFenced_ = true;
            } else if (pending_ != 0) {
                // Exactly one callback is still owed for the in-flight request.
                // A frame from the new segment does NOT prove it already arrived.
                fenced_ = true;
                callbackOwed_ = true;
                // And consuming it proves nothing either: a duplicate can follow.
                // Only teardown (or an isolated callback context) can prove the
                // old generation is gone, so no request may be armed before that.
                hardFenced_ = true;
            } else if (generationCallbacks_ > 0) {
                // A duplicate of an already rejected callback may still arrive.
                fenced_ = true;
                hardFenced_ = true;
            }
        }
        pending_ = 0;
        settled_ = false;
        generationRequests_ = 0;
        generationCallbacks_ = 0;
        generation_ = generation;
        teardownProven_ = false;
    }
    // Positive ordering evidence from the new segment (its first accepted
    // FRAMEREADY): a callback already queued before those frames would have
    // been delivered. Not proof while a request from the fenced generation is
    // still owed -- the firmware delivered that one late. Never clears a
    // post-settlement fence: a duplicate has no ordering guarantee.
    void quiesceSegment() {
        if (!callbackOwed_) fenced_ = false;
    }
    // Pipeline teardown (UNLOADCOMPLETED): no callback can remain. Proof is
    // kept for the next reset so a settled run does not hard-fence the next load.
    void quiesceTeardown() {
        fenced_ = false;
        hardFenced_ = false;
        callbackOwed_ = false;
        teardownProven_ = true;
    }

    uint64_t requested() const { return requested_; }
    uint64_t completed() const { return completed_; }
    uint64_t completedGeneration() const { return completedGeneration_; }
    uint64_t pending() const { return pending_; }
    uint64_t pendingGeneration() const { return pendingGeneration_; }
    uint64_t generation() const { return generation_; }
    uint64_t callbacks() const { return callbacks_; }
    uint64_t staleRejected() const { return staleRejected_; }
    bool settled() const { return settled_; }
    bool quiescent() const { return !fenced_ && !hardFenced_; }
    bool hardFenced() const { return hardFenced_; }

private:
    uint64_t generation_ = 0; // mirrors the session generation (set by reset)
    uint64_t requested_ = 0;
    uint64_t completed_ = 0;
    uint64_t completedGeneration_ = 0;
    uint64_t pending_ = 0;
    uint64_t pendingGeneration_ = 0;
    uint64_t callbacks_ = 0;
    uint64_t staleRejected_ = 0;
    // Per-generation callback/request balance, cleared by reset().
    uint64_t generationRequests_ = 0;
    uint64_t generationCallbacks_ = 0;
    uint64_t context_ = 0; // registration context of the callback source
    bool settled_ = false;
    bool fenced_ = false;      // a callback from before the last reset may still arrive
    bool callbackOwed_ = false; // reset over an in-flight request: exactly one is due
    bool hardFenced_ = false;  // a settled callback may duplicate: teardown only
    bool teardownProven_ = false; // UNLOADCOMPLETED proved no callback remains
};

// Publish the EOS bookkeeping into the stats snapshot. The caller holds the
// lock that guards both objects (the adapter's stats mutex).
inline void publishEosStats(PipelineStats& stats, const EosTracker& eos) {
    stats.eosSettled = eos.settled();
    stats.eosRearmBlocked = !eos.quiescent() || eos.settled();
    stats.eosHardFenced = eos.hardFenced();
    stats.eosRequested = eos.requested();
    stats.eosCompleted = eos.completed();
    stats.eosPending = eos.pending();
    stats.eosPendingGeneration = eos.pendingGeneration();
    stats.eosSettledRequest = eos.completed();
    stats.eosSettledGeneration = eos.completedGeneration();
    stats.eosCallbacks = eos.callbacks();
    stats.eosStaleRejected = eos.staleRejected();
}

// Record an error raised while handling a callback, under the caller's stats
// lock: a callback whose Load registration was retired must not overwrite the
// current load's error statistics (the same mutex that retires it guards this
// check). Returns true when recorded.
bool recordCallbackErrorIfCurrent(PipelineStats& stats, const EosTracker& eos,
                                  uint64_t callbackContext, const std::string& raw);

// Startup/seek setup outcome. Kodi needs BOTH decode-time setup and the
// segment event; a segment event alone does not make a sequence applied, so
// an accepted segment with a failed decode-time call is Failed, not started.
// A merely unavailable pipeline (getPipeline() null) is Deferred and retried.
enum class SetupOutcome { Applied, Deferred, Failed };
inline SetupOutcome classifySetup(bool ttdOk, bool segmentOk, bool segmentDeferred) {
    if (ttdOk && segmentOk) return SetupOutcome::Applied;
    if (segmentDeferred) return SetupOutcome::Deferred;
    return SetupOutcome::Failed;
}
// Post-flush seek setup fence. flush() closes it and it opens only once the
// seek sequence (setTimeToDecode + sendSegmentEvent) has actually been
// applied. A deferred or failed segment event keeps it closed, so a late
// pre-seek callback can never republish presentation or count as progress.
class SeekSetup {
public:
    enum class Action { None, ApplySequence, RetrySegment };

    void onLoad() { state_.store(State::Idle); }
    void onFlush() { state_.store(State::Waiting); }
    // armSeek(): the demuxer was repositioned, the sequence runs on the next
    // video feed. The fence stays closed through the demux seek itself.
    void arm() {
        State expected = State::Waiting;
        state_.compare_exchange_strong(expected, State::Armed);
    }
    Action onVideoFeed() {
        State expected = State::Armed;
        if (state_.compare_exchange_strong(expected, State::Applying))
            return Action::ApplySequence;
        if (state_.load() == State::Deferred) return Action::RetrySegment;
        return Action::None;
    }
    void onSequenceResult(bool ttdOk, bool segmentOk, bool deferred) {
        State expected = State::Applying;
        // Both decode-time operations must succeed: a segment event alone does
        // not make the seek land.
        const bool applied = ttdOk && segmentOk;
        state_.compare_exchange_strong(expected,
                                       applied ? State::Confirmed
                                               : (deferred ? State::Deferred : State::Failed));
    }
    // The deferred retry repeats whichever operation failed, so it reports
    // both outcomes again -- never just the segment event.
    void onRetryResult(bool ttdOk, bool segmentOk) {
        State expected = State::Deferred;
        state_.compare_exchange_strong(expected,
                                       (ttdOk && segmentOk) ? State::Confirmed : State::Failed);
    }
    bool fenced() const {
        const State s = state_.load();
        return s != State::Idle && s != State::Confirmed;
    }
    bool deferred() const { return state_.load() == State::Deferred; }
    bool failed() const { return state_.load() == State::Failed; }
    bool confirmed() const { return state_.load() == State::Confirmed; }

private:
    enum class State { Idle, Waiting, Armed, Applying, Deferred, Confirmed, Failed };
    std::atomic<State> state_{State::Idle};
};

// Portable event identity for CallbackDispatch: the numeric Starfish
// constants live in the SDK header, which is not part of the host build.
enum class CallbackEvent {
    FrameReady,
    LoadCompleted,
    UnloadCompleted,
    EndOfStream,
    Playing,
    Paused,
    BufferFull,
    DroppedFrame,
    IntError,
    StrError,
    Other
};

// The adapter's callback decision state machine, extracted from the
// TARGET_WEBOS-only implementation so the host suite exercises the actual
// dispatch instead of only EosTracker. The adapter owns the state and the
// unlocked ABI calls; this class decides, under the stats lock, what an event
// means and whether an ABI result may still be committed. A callback can pass
// the entry context check, block in Play()/setHdrInfo(), and resume after a
// newer Load registered: commitPlay/commitHdr re-check the registration under
// the lock before touching the newer load's readiness.
class CallbackDispatch {
public:
    // The adapter's state. References, not ownership: the adapter keeps its
    // members and the dispatcher works on them under the same mutex.
    struct State {
        std::mutex& mutex;
        PipelineStats& stats;
        EosTracker& eos;
        SeekSetup& seek;
        CallbackGap& frameGap;
        uint64_t& eventSeq;
        bool& playOk;
        bool& playFailed;
        std::string& pendingHdr;
    };

    struct Actions {
        bool notify = false;
        bool wantPlay = false;
        std::string wantHdr;
        bool stale = false; // rejected by the Load registration gate
    };

    explicit CallbackDispatch(State state) : state_(state) {}

    // One firmware callback. Locks the stats mutex for its whole body. A
    // callback from an older Load registration is dropped before any event is
    // processed: an old UNLOADCOMPLETED would otherwise clear a pending EOS
    // and satisfy unload() with a previous pipeline's teardown.
    Actions onEvent(uint64_t callbackContext, CallbackEvent event, int rawType,
                    const char* rawName, int64_t numValue, const std::string& text,
                    int64_t nowMs);

    // Admit the Play that follows a LOADCOMPLETED, after the deferred HDR
    // dispatch ran. A true return reserves this callback's dispatch of the
    // generation's single initial Play; the reservation is KEPT (false return)
    // while HDR signalling is Pending -- the firmware only stored the payload --
    // or after it failed, so a later accepted resolution still dispatches that
    // Play instead of the attempt losing it. False also when no Play is
    // reserved, or the reservation was already dispatched: a duplicate
    // LOADCOMPLETED must not produce a second Play. Returns false, changing
    // nothing, when the Load registration is no longer current.
    bool admitPlay(uint64_t callbackContext);

    // The admitted Play is about to cross the ABI: count the invocation and
    // record it in the ordered startup trace, before the unlocked call. The
    // caller invokes the ABI and then commitPlay().
    void beginPlay(uint64_t callbackContext);

    // The admitted Play could not be invoked (no pipeline was pinned for this
    // registration): hand the reservation back so a later callback dispatches
    // it instead of the attempt silently losing its only Play.
    bool deferPlay(uint64_t callbackContext);

    // Commit the result of an unlocked Play(). Returns false (and changes
    // nothing) when the callback's Load registration is no longer current;
    // true when the result was committed.
    bool commitPlay(uint64_t callbackContext, bool ok);

    // Commit the result of an unlocked setHdrInfo(). Returns false (changing
    // nothing) when the Load registration is no longer current; true when the
    // callback is current -- the result is committed, or the payload is parked
    // for the next LOADCOMPLETED when apiPresent is false.
    bool commitHdr(uint64_t callbackContext, const std::string& payload, bool apiPresent, bool ok);

private:
    State state_;
};

// Drain-stage EOS dispatch. A rearm refused by the EOS fence never reached
// the firmware, so it waits for bounded quiescence instead of consuming the
// ABI retry budget; only real pushEOS calls count as attempts.
class EosDrainPolicy {
public:
    enum class Action { Send, WaitQuiescence, FailQuiescence, Retry, Fail };
    static constexpr int64_t kQuiescenceTimeoutNs = 15000LL * 1000 * 1000;
    static constexpr int kMaxAbiAttempts = 3;

    // Per drain tick: blockedForNs < 0 means the rearm is not blocked.
    Action onTick(bool rearmBlocked, int64_t blockedForNs) const {
        if (!rearmBlocked) return Action::Send;
        return blockedForNs >= kQuiescenceTimeoutNs ? Action::FailQuiescence
                                                    : Action::WaitQuiescence;
    }
    // pushEos() returned false. abiInvoked: the firmware call was actually made.
    Action onPushFailed(bool abiInvoked) {
        if (!abiInvoked) return Action::WaitQuiescence;
        return ++abiAttempts_ >= kMaxAbiAttempts ? Action::Fail : Action::Retry;
    }
    int abiAttempts() const { return abiAttempts_; }

private:
    int abiAttempts_ = 0;
};

// The production stage transition: the feed-stage watchdog owns stage 1 and
// the drain-stage EOS policy owns stage 2. main.cpp drives this one object so
// the host suite exercises the same handoff, including a callback that is
// still in flight from the generation the drain started in.
class DrainHandoff {
public:
    // Load/seek: back to the feed stage with fresh watchdog and EOS budgets.
    void reset(int64_t nowNs, uint64_t frameReady = 0, uint64_t acceptedPackets = 0) {
        draining_ = false;
        watchdog_.reset(nowNs, frameReady, acceptedPackets);
        eos_ = EosDrainPolicy{};
    }
    // Stage 1: one feed tick. Only the watchdog can ask for a preroll escape
    // or a failure here.
    WatchdogAction feedTick(int64_t nowNs, bool loaded, uint64_t frameReady,
                            uint64_t acceptedPackets) {
        return draining_ ? WatchdogAction::None
                         : watchdog_.tick(nowNs, loaded, frameReady, acceptedPackets);
    }
    bool prerollEscape() const { return watchdog_.prerollEscape(); }
    // All packets accepted: the watchdog releases the run and the EOS policy
    // takes over. Idempotent -- a delayed callback cannot re-enter stage 1.
    void enterDrain() {
        if (draining_) return;
        draining_ = true;
        watchdog_.disarm();
    }
    bool draining() const { return draining_; }
    // Stage 2: one drain tick with the EOS fence state as the adapter
    // publishes it (rearmBlocked = !quiescent || settled).
    EosDrainPolicy::Action drainTick(bool rearmBlocked, int64_t blockedForNs) {
        return eos_.onTick(rearmBlocked, blockedForNs);
    }
    // pushEos() returned false. abiInvoked distinguishes a fence refusal
    // (never reached the firmware) from a real ABI retry.
    EosDrainPolicy::Action onPushFailed(bool abiInvoked) { return eos_.onPushFailed(abiInvoked); }
    int abiAttempts() const { return eos_.abiAttempts(); }

private:
    ProgressWatchdog watchdog_;
    EosDrainPolicy eos_;
    bool draining_ = false;
};

// Seek-mode landing evidence. Seek 1 and seek 2 land in different segments:
// the seek-2 PTS says nothing about seek 1, so each landing is latched when it
// is observed instead of being recomputed from the current presentation (a
// valid 333 ms seek-2 landing used to un-prove seek 1 and block until 1 s).
class SeekLanding {
public:
    void reset() { seek1_ = seek2_ = false; }
    // Fresh post-seek-1 presentation sample (the caller proves freshness with
    // its seek frame baseline).
    void observeSeek1(bool freshPresentation, int64_t ptsNs, int64_t landingPtsNs) {
        if (freshPresentation && ptsNs >= landingPtsNs) seek1_ = true;
    }
    // Seek 1 landed by the feed stage's frame-progress dispatch proof.
    void markSeek1() { seek1_ = true; }
    // Fresh post-seek-2 presentation sample; the caller only observes it once
    // seek 2 was dispatched (its baseline moved).
    void observeSeek2(bool freshPresentation) {
        if (freshPresentation) seek2_ = true;
    }
    bool seek1Landed() const { return seek1_; }
    bool seek2Landed() const { return seek2_; }

private:
    bool seek1_ = false;
    bool seek2_ = false;
};

// Seek-mode drain sequencing. EOS is never sent while a required seek is
// still pending: an early EOS suppresses seek 2 permanently yet still lets
// the run report done.
enum class SeekDrainAction {
    FireSeek2, // seek-1 landing observed: dispatch the second seek
    WaitSeek2, // seek 2 still required but not due yet (caller bounds the wait)
    SendEos,   // no required seek pending: the EOS path may run
};
inline SeekDrainAction seekDrainAction(bool seekMode, bool seek1Dispatched,
                                       bool seek2Dispatched, bool seek1Landed,
                                       bool seek2Landed) {
    if (!seekMode) return SeekDrainAction::SendEos;
    if (!seek1Dispatched || !seek1Landed) return SeekDrainAction::WaitSeek2;
    if (!seek2Dispatched) return SeekDrainAction::FireSeek2;
    // Dispatch is not landing: EOS waits for a fresh presentation from the
    // second segment too (the caller bounds this wait with a timeout).
    return seek2Landed ? SeekDrainAction::SendEos : SeekDrainAction::WaitSeek2;
}

// Audio-switch reprime window. The switch repositions the demuxer near
// presentation, but a backward keyframe seek re-reads target audio from well
// before it. Packets ending outside the window are stale (they belong to the
// old read position), and an accepted target packet only proves the switch
// when it is near the reprime point -- on both sides: audio far ahead of it
// says nothing about the target track having data at the switch.
class SwitchReprimeWindow {
public:
    static constexpr int64_t kNearWindowNs = 500LL * 1000 * 1000;

    void arm(int64_t reprimeNs) {
        reprimeNs_ = reprimeNs;
        armed_ = true;
        latched_ = false;
    }
    void settle() { armed_ = false; }
    bool armed() const { return armed_; }
    bool staleAudio(int64_t endNs) const { return armed_ && endNs < reprimeNs_ - kNearWindowNs; }
    bool acceptedNear(int64_t ptsNs) const {
        return armed_ && ptsNs >= reprimeNs_ - kNearWindowNs &&
               ptsNs <= reprimeNs_ + kNearWindowNs;
    }
    // Latch at the moment a target packet is accepted: a later accepted
    // packet outside the window must not erase the qualifying one.
    void onAccepted(int64_t ptsNs) {
        if (acceptedNear(ptsNs)) latched_ = true;
    }
    bool qualifyingAccepted() const { return armed_ && latched_; }

private:
    bool armed_ = false;
    bool latched_ = false;
    int64_t reprimeNs_ = 0;
};

enum class FeedResult { Ok, BufferFull, Error };

// Audio admission for the first-feed setup barrier: retained while the video
// setup is still pending, refused when it failed, free once it applied.
inline FeedResult audioFeedAdmission(VideoSetupGate gate) {
    switch (gate) {
        case VideoSetupGate::NotRequired:
        case VideoSetupGate::Applied: return FeedResult::Ok;
        case VideoSetupGate::Pending: return FeedResult::BufferFull;
        case VideoSetupGate::Failed: return FeedResult::Error;
    }
    return FeedResult::BufferFull;
}

// Record a setup decision as made for the generation it was made in. Every
// caller (load, start sequence, seek sequence, deferred retry) goes through
// here, so a decision can never be read as belonging to another segment.
inline void setVideoSetupGate(PipelineStats& stats, VideoSetupGate gate) {
    stats.videoSetup = gate;
    stats.videoSetupGeneration = stats.generation;
}

// A flush starts a new segment generation of the same Load. The barrier is
// re-armed for it: the previous segment's Applied decision must not let audio
// into a segment whose decode-time and segment setup have not been applied yet.
// A Load that declared no video has nothing to wait for in any generation.
inline void rearmVideoSetupGate(PipelineStats& stats) {
    stats.videoSetup = stats.videoSetup == VideoSetupGate::NotRequired
                           ? VideoSetupGate::NotRequired
                           : VideoSetupGate::Pending;
    stats.videoSetupGeneration = stats.generation;
}

// The same admission, from the pipeline's own state: a gate decided in a
// previous generation is not this segment's decision, so dependent audio waits
// until the generation it belongs to records one.
inline FeedResult audioFeedAdmission(const PipelineStats& stats) {
    if (stats.videoSetup == VideoSetupGate::NotRequired) return FeedResult::Ok;
    if (stats.videoSetupGeneration != stats.generation) return FeedResult::BufferFull;
    return audioFeedAdmission(stats.videoSetup);
}

// Feed admission for a setup outcome: only an applied sequence lets the packet
// through; a deferred one retains it (BufferFull) and a rejected one refuses it
// (Error), because the pipeline has no decode-time state for this segment.
inline FeedResult feedAdmission(SetupOutcome outcome) {
    switch (outcome) {
        case SetupOutcome::Applied: return FeedResult::Ok;
        case SetupOutcome::Deferred: return FeedResult::BufferFull;
        case SetupOutcome::Failed: return FeedResult::Error;
    }
    return FeedResult::Error;
}

// The firmware answers Feed() with a small JSON object, measured on device:
//   {"returnValue":"Ok"}  /  {"returnValue":"BufferFull"}
// (older builds replied with the bare token).
//
// A hand-rolled substring search was not enough: it accepted nested successes,
// duplicate or contradictory keys and malformed documents. This parses the
// reply and accepts exactly one shape - an object whose only member is
// "returnValue" with one of the two documented values - or the bare token.
// Anything else is an Error: never an accepted packet.
inline FeedResult classifyFeedResponse(std::string_view response) {
    constexpr std::string_view kPad = " \t\r\n";
    const size_t first = response.find_first_not_of(kPad);
    if (first == std::string_view::npos) return FeedResult::Error;
    const std::string_view token =
        response.substr(first, response.find_last_not_of(kPad) - first + 1);
    if (token == "Ok") return FeedResult::Ok;
    if (token == "BufferFull") return FeedResult::BufferFull;
    if (token.size() < 2 || token.front() != '{' || token.back() != '}') return FeedResult::Error;

    // Decode the object rather than scanning its bytes: a raw search for
    // "returnValue" is defeated by an escaped key ("return\u0056alue") next to a
    // duplicate plain one, which parses to a success while the scan sees a
    // single key. nlohmann keeps the last duplicate, so duplicates are counted
    // on the DECODED members with a parser callback and refused.
    nlohmann::json doc;
    size_t returnValueMembers = 0;
    size_t totalMembers = 0;
    try {
        doc = nlohmann::json::parse(
            token.begin(), token.end(),
            [&](int, nlohmann::json::parse_event_t event, nlohmann::json& parsed) {
                if (event != nlohmann::json::parse_event_t::key) return true;
                if (!parsed.is_string()) return true;
                ++totalMembers;
                if (parsed.get_ref<const std::string&>() == "returnValue") ++returnValueMembers;
                return true;
            });
    } catch (const nlohmann::json::exception&) {
        return FeedResult::Error;
    }
    // Exactly one member, named returnValue: unknown, contradictory or nested
    // replies are errors, never an accepted packet.
    if (!doc.is_object() || totalMembers != 1 || returnValueMembers != 1)
        return FeedResult::Error;
    const auto it = doc.find("returnValue");
    if (it == doc.end() || !it->is_string()) return FeedResult::Error;
    const std::string& value = it->get_ref<const std::string&>();
    if (value == "Ok") return FeedResult::Ok;
    if (value == "BufferFull") return FeedResult::BufferFull;
    return FeedResult::Error;
}

// Teardown bookkeeping: at most one Unload ABI call per Load, and an observed
// UNLOADCOMPLETED is the only evidence that a teardown happened.
//
//  - the destructor used to call unload() again after an explicit successful
//    unload: a clean run reported two Unload calls for one completion (tv_run
//    rejects "two unloads/one completion") and tore down a pipeline that was
//    already gone;
//  - a repeat while the first call was still in flight could report success
//    although nothing had observed the first teardown.
//
// A repeat after an observed completion is idempotent success without an ABI
// call; a repeat while a teardown is in flight or unproven reports Pending, so
// neither the destructor nor a second stop can turn an unobserved teardown
// into success. Nothing here calls the ABI: the caller keeps the thread it
// already uses and decides when to invoke Unload.
class UnloadLifecycle {
public:
    // What a teardown caller must do: invoke the ABI now, treat the teardown as
    // already done, or report the unresolved in-flight/unproven call.
    enum class Action { InvokeAbi, AlreadyComplete, Pending };

    // A Load arms a fresh teardown for the pipeline it installs.
    void onLoad() { state_ = State::Idle; }

    Action begin() {
        switch (state_) {
            case State::Idle:
                state_ = State::Invoking;
                return Action::InvokeAbi;
            case State::Complete:
                return Action::AlreadyComplete;
            case State::Invoking:
            case State::Awaiting:
            case State::Unproven:
                return Action::Pending;
        }
        return Action::Pending;
    }

    // The ABI call returned false or threw: nothing was torn down.
    void onAbiRefused() {
        if (state_ == State::Invoking) state_ = State::Unproven;
    }
    // The ABI call returned true; the caller bounds the wait for the completion.
    void onAwaitingCompletion() {
        if (state_ == State::Invoking) state_ = State::Awaiting;
    }
    // UNLOADCOMPLETED arrived for the current Load registration: the one
    // positive teardown evidence. It wins from any state, because a late
    // completion disproves an earlier timeout.
    void onCompletionObserved() { state_ = State::Complete; }
    // No completion within the caller's bound: the teardown is unproven and
    // must not be re-invoked.
    void onTimeout() {
        if (state_ == State::Invoking || state_ == State::Awaiting) state_ = State::Unproven;
    }

    bool complete() const { return state_ == State::Complete; }

private:
    enum class State { Idle, Invoking, Awaiting, Complete, Unproven };
    State state_ = State::Idle;
};

// Starfish BUFFERSTREAM pipeline boundary. The Starfish implementation
// exists only on TARGET_WEBOS (src/player/starfish_pipeline.cpp);
// host/tests use stats/payload code paths only.
class PipelineAdapter {
public:
    virtual ~PipelineAdapter() = default;
    virtual bool load(const LoadSpec& spec, std::string& error) = 0;
    virtual FeedResult feed(const Packet& packet) = 0;
    // Single-invocation teardown: at most one Unload ABI call per Load. True
    // only from an observed UNLOADCOMPLETED; a repeat after one is a no-op
    // success, and false is returned on refusal, timeout, or while an earlier
    // call is still unresolved.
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
