#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <thread>
#include <type_traits>
#include <vector>

// Always-on flight recorder (Astra ruling 2026-12-14, section 3-5).
//
// Producers (frame thread, playback workers, pipeline callbacks, input
// admission) only ever push a fixed-size typed record into a preallocated
// single-producer/single-consumer queue: no allocation, no formatting, no
// locks, no I/O, and no waiting — a full queue drops and counts. One dedicated
// low-duty-cycle reporter thread drains the queues in bounded batches, assigns
// publication sequence numbers and owns every history. HTTP workers serialize
// copies; they never touch a live application object.
//
// Event code convention: `<area>.<subject>.<verb>` in snake_case, dot
// separated, permanently stable ("session.open.requested"). A code is a query
// key: never rename one, add a new one. Every code carries one subsystem and a
// documented meaning for its two numeric fields (a, b) — the recorder holds no
// strings and no free-form text, so a code plus its numbers is the whole
// message.

namespace platform {

enum class Level : std::uint8_t { Trace, Debug, Info, Warn, Error, Fatal };
enum class Subsystem : std::uint8_t {
    App,
    Session,
    Core,
    Io,
    Pipeline,
    Subtitle,
    Ui,
    State,
    Ether,
};
// Astra's evidence language: what a record is evidence OF.
enum class Evidence : std::uint8_t { Observed, Derived, Inferred, Unknown };
// Logical execution context, not an OS thread id.
enum class ProducerSlot : std::uint8_t { Frame, Http, Io, Pipeline, Subtitle, Session, Recorder };
enum class RouteId : std::uint8_t { None, Hello, Shell, Sources, AddSource, Player, Spike, Home, Detail };
// Progress markers a frame can be stuck in (the ones this app actually has).
enum class FramePhase : std::uint8_t {
    None,
    Input,
    SessionTick,
    CommandApply,
    SubtitleStop,
    MediaClose,
    PipelineUnload,
    PipelineReload,
    Render,
    Capture,
    Swap,
};

const char* levelName(Level level) noexcept;
const char* subsystemName(Subsystem subsystem) noexcept;
const char* evidenceName(Evidence evidence) noexcept;
const char* producerName(ProducerSlot slot) noexcept;
const char* routeName(RouteId route) noexcept;
const char* framePhaseName(FramePhase phase) noexcept;

// The wire vocabulary. `a`/`b` meanings are documented per code, because the
// record deliberately carries no strings.
enum class EventCode : std::uint16_t {
    // Process / recorder.
    AppBoot,                 // a = avformat version, b = libass version
    AppSurfaceReady,         // a = exported width, b = exported height
    AppSurfaceFailed,        // fatal: the exported plane could not be created
    AppFontLoaded,
    AppFontFallback,         // warn: the baked bitmap font is what painted
    AppFrameLoopStarted,
    AppFrameProgressLate,    // a = ageMs, framePhase = last observed phase
    AppFrameProgressRecovered, // a = gapMs
    AppCloseRequested,       // a = close reason (platform::CloseReason)
    AppCloseCompleted,       // a = cleanup complete, b = elapsedMs
    AppCloseIncomplete,      // a = missed stage, b = close reason
    DebugApiListening,       // a = port, b = 1 when bound on any interface
    DebugApiDisabled,        // a = enabled, b = token present
    DebugApiBindFailed,      // a = requested port
    DebugApiStopped,
    RecorderProducerDrop,    // a = total producer drops, b = this drain's drops
    // Input and the one command admission path.
    InputReceived,           // a = key code, commandId = admission (0 when refused)
    CommandAdmitted,         // commandId, a = op, b = key
    CommandRejected,         // a = op, b = reason code (see OpReject)
    CommandApplyStarted,     // commandId, a = queue delay us
    CommandCompleted,        // commandId, a = queue delay us, b = apply duration us
    CommandCancelled,        // commandId, a = apply duration us (route changed first)
    // UI transitions.
    UiRouteChanged,          // routeBefore, routeAfter, a = routeGeneration
    UiOpenPending,           // commandId, routeBefore
    UiOpenCancelled,         // commandId, routeBefore
    UiOpenTimedOut,          // a = waitedMs
    UiPlaybackNotice,        // attempt, a = reason code, b = notice kind
    // Playback lifecycle.
    SessionOpenRequested,    // attempt, commandId, a = source category
    SessionOpenFailed,       // attempt, a = failure category
    SessionPhaseChanged,     // a = phaseBefore, b = phaseAfter
    SessionStopStarted,      // attempt, a = reason, commandId = originating command
    SessionStopCompleted,    // attempt, a = durationUs, b = cleanup ok
    SessionStopFailed,       // attempt, a = durationUs
    SessionTerminal,         // attempt, a = outcome, b = typed failure reason
    // Durable state.
    StateDirResolved,        // a = durable, b = verified
    StateSourcesApplied,     // a = source count
    StateSourcesSessionOnly,
    StateSourcesRejected,    // a = refusal category
    // Blocking-operation spans (the owning lanes emit these; the vocabulary
    // lives here so the contract has one spelling).
    SubtitleStopStarted,
    SubtitleStopCompleted,   // a = durationUs, b = ok
    IoCloseStarted,
    IoCloseCompleted,        // a = durationUs, b = ok
    PipelineUnloadStarted,
    PipelineUnloadCompleted, // a = durationUs, b = ok
    PipelineReloadStarted,
    PipelineReloadCompleted, // a = durationUs, b = ok
    // Frame-budget whole-window summary published (frame_metrics):
    // a = samples in the run window, b = frames over the 16.6 ms budget.
    FrameBudgetSummary,
};

const char* eventCodeName(EventCode code) noexcept;
// The subsystem a code belongs to (table-owned: a code cannot drift owners).
Subsystem eventSubsystem(EventCode code) noexcept;

// Refusal categories a command is rejected with (CommandRejected::b). A
// category, never a message: a code plus a number is the whole record.
enum class RejectReason : std::uint8_t { None, QueueFull, UriTooLong, InvalidKey, TextTooLong };
// Where an attempt's source came from, not which source (privacy): a signed
// link, a path or a host name never enters the recorder. Mirrors
// media::SourceType, which is the vocabulary the resolver already uses.
enum class SourceCategory : std::uint8_t { None, LocalFile, Http, Ether, Unknown };
// Terminal outcome of an attempt, mirroring the session's own vocabulary.
enum class SessionOutcomeId : std::uint8_t {
    None,
    NaturalEnd,
    Cancelled,
    UserStop,
    Failed,
};

struct EventFields {
    Level level = Level::Info;
    Evidence evidence = Evidence::Observed;
    RouteId routeBefore = RouteId::None;
    RouteId routeAfter = RouteId::None;
    FramePhase framePhase = FramePhase::None;
    std::uint64_t attempt = 0;
    std::uint64_t segment = 0;
    std::uint64_t pipelineGeneration = 0;
    std::uint64_t trackRevision = 0;
    std::uint64_t commandId = 0;
    std::int64_t a = 0;
    std::int64_t b = 0;
};

// One publication record: 88 bytes, trivially copyable, no strings.
struct EventRecord {
    std::uint64_t monoNs = 0; // occurrence, steady clock (assigned by producer)
    std::uint64_t seq = 0;    // publication cursor (assigned by the reporter)
    std::uint64_t attempt = 0;
    std::uint64_t segment = 0;
    std::uint64_t pipelineGeneration = 0;
    std::uint64_t trackRevision = 0;
    std::uint64_t commandId = 0;
    std::int64_t a = 0;
    std::int64_t b = 0;
    std::uint16_t code = 0; // EventCode
    std::uint8_t level = 0;
    std::uint8_t subsystem = 0;
    std::uint8_t evidence = 0;
    std::uint8_t producer = 0;
    std::uint8_t routeBefore = 0;
    std::uint8_t routeAfter = 0;
    std::uint8_t framePhase = 0;
    std::uint8_t flags = 0; // bit 0: reserved critical (kept in the critical ring)
};
static_assert(sizeof(EventRecord) <= 128, "event record must stay within 128 bytes");
static_assert(std::is_trivially_copyable_v<EventRecord>);

// One-second historical sample (<=512 bytes). Interval facts are kept apart
// from cumulative counters, and the ring is independent of the event ring: an
// error burst cannot erase the last minutes of history.
struct Sample {
    std::uint64_t monoNs = 0;
    std::uint32_t intervalMs = 0;
    std::uint32_t heartbeatAgeMs = 0;
    std::uint64_t frame = 0;          // last frame index the heartbeat reported
    std::uint64_t eventsPublished = 0; // published during this interval
    std::uint64_t producerDrops = 0;   // cumulative
    std::uint64_t overwritten = 0;     // cumulative
    std::uint64_t queueHighWater = 0;  // max queued records seen at a drain
    std::uint32_t reporterDrainUs = 0; // mean drain time during the interval
    std::uint8_t route = 0;            // RouteId
    std::uint8_t phase = 0;            // FramePhase
    std::uint8_t frameLate = 0;        // progress was reported late this second
};
static_assert(sizeof(Sample) <= 512, "sample must stay within 512 bytes");

struct ClockAnchor {
    std::int64_t monoNs = 0;
    std::int64_t utcMs = 0;
    std::uint32_t uncertaintyMs = 2; // the pairing is not sampled atomically
};

struct RecorderCounters {
    std::uint64_t attempted = 0;    // record() calls
    std::uint64_t published = 0;    // seq assigned
    std::uint64_t suppressed = 0;   // below the detail floor
    std::uint64_t producerDrops = 0; // queue full (never waited)
    std::uint64_t overwritten = 0;  // event-ring ring-wrap losses
    std::uint64_t criticalEvents = 0;
    std::uint64_t sampleGaps = 0;
    std::uint64_t reporterWakes = 0;
    std::uint64_t reporterDrainUs = 0; // total drain time, us
    std::uint64_t maxReporterLagMs = 0;
    std::uint64_t storageBytes = 0;
    std::uint64_t queueHighWater = 0;
};

// Build identity served by /diagnostics (compile-time facts + runtime mode).
struct BuildInfo {
    const char* version = "0.0.0-dev";
    const char* commit = "unknown";
    bool dirty = false;
    const char* mode = "production"; // production | spike | headless
    bool ffmpeg = false;
    bool libass = false;
};

class Recorder {
public:
    static constexpr std::size_t kEventCapacity = 4096;
    static constexpr std::size_t kCriticalCapacity = 128;
    static constexpr std::size_t kSampleCapacity = 180;
    // Bounded producer handoff: one slot per ProducerSlot.
    static constexpr std::size_t kQueueCapacity = 256;
    static constexpr std::size_t kProducerCount = 7;
    static constexpr std::size_t kClockAnchors = 16;
    static constexpr int kReporterIntervalMs = 100;
    static constexpr int kSampleIntervalMs = 1000;
    static constexpr int kAnchorIntervalMs = 30000;
    static constexpr int kFrameLateMs = 250;

    Recorder();
    ~Recorder();
    Recorder(const Recorder&) = delete;
    Recorder& operator=(const Recorder&) = delete;

    // ---- producer side: no allocation, no locks, no I/O, never waits ----
    bool record(ProducerSlot slot, EventCode code, const EventFields& fields = {}) noexcept;
    // Frame progress marker: two atomic stores, updated once per frame.
    void frameHeartbeat(FramePhase phase, std::uint64_t frameIndex) noexcept;
    void setActive(bool active) noexcept; // arms late-progress detection
    // Detail floor: trace/debug below it is counted as suppressed. Info and
    // above is the mandatory channel and is never gated.
    void setDetailLevel(Level level) noexcept;
    Level detailLevel() const noexcept;
    void setMode(const char* mode) noexcept; // "production" | "spike" | "headless"

    // ---- consumer side ----
    // Blocks until the reporter has drained everything pushed so far (tests and
    // shutdown; never called from a producer).
    void flush();
    BuildInfo build() const noexcept;
    const char* bootId() const noexcept { return bootId_; }
    RecorderCounters counters() const noexcept;
    // Copies up to `max` published events with seq > since, oldest first. The
    // retention bounds come back through the pointers, so a caller can report a
    // gap instead of concealing one.
    std::size_t eventsSince(std::uint64_t since, EventRecord* out, std::size_t max) const;
    std::size_t eventsRange(std::uint64_t* oldestSeq, std::uint64_t* latestSeq) const;
    std::size_t criticalEvents(EventRecord* out, std::size_t max) const;
    // Samples at least as new as monoNs >= now - windowNs, oldest first.
    std::size_t samplesWithin(std::int64_t windowNs, Sample* out, std::size_t max) const;
    std::size_t clockAnchors(ClockAnchor* out, std::size_t max) const;
    // Wall-clock mapping derived from the anchors (never a wall-clock call per
    // event). *known is false when the event predates the first anchor.
    std::int64_t utcMsFor(std::int64_t monoNs, bool* known) const;
    std::uint32_t heartbeatAgeMs() const noexcept;
    FramePhase lastFramePhase() const noexcept;

private:
    // Lock-free SPSC ring of fixed records. The producer only moves `head`, the
    // reporter only moves `tail`; a full queue refuses instead of waiting.
    class EventQueue {
    public:
        bool tryPush(const EventRecord& record) noexcept;
        bool tryPop(EventRecord& out) noexcept;
        std::uint64_t dropped() const noexcept { return dropped_.load(std::memory_order_relaxed); }
        std::size_t size() const noexcept;

    private:
        std::array<EventRecord, kQueueCapacity> slots_{};
        std::atomic<std::size_t> head_{0};
        std::atomic<std::size_t> tail_{0};
        std::atomic<std::uint64_t> dropped_{0};
    };

    void run();
    void drainOnce();
    // Barrier drain for an explicit flush(): bounded, so a producer that never
    // stops still cannot pin the reporter.
    void drainUntilEmpty();
    void drainQueue(ProducerSlot slot);
    void publish(const EventRecord& record);
    void publishLateProgress(std::int64_t nowNs);
    void appendSample(std::int64_t nowNs);
    void appendAnchor(std::int64_t nowNs);
    void markFlushed();

    std::array<EventQueue, kProducerCount> queues_{};

    // Publication history: written only by the reporter, read by consumers.
    mutable std::mutex historyMutex_;
    std::vector<EventRecord> events_;
    std::vector<EventRecord> critical_;
    std::vector<Sample> samples_;
    std::array<ClockAnchor, kClockAnchors> anchors_{};
    std::size_t anchorCount_ = 0;
    std::uint64_t published_ = 0;

    // Producer read-mostly state.
    std::atomic<std::uint64_t> attempted_{0};
    std::atomic<std::uint64_t> suppressed_{0};
    std::atomic<Level> detailLevel_{Level::Info};
    std::atomic<std::int64_t> heartbeatNs_{0};
    std::atomic<std::uint64_t> heartbeatFrame_{0};
    std::atomic<std::uint8_t> heartbeatPhase_{0};
    std::atomic<bool> active_{false};

    // Reporter-only state.
    std::uint64_t lastDrops_ = 0;
    std::uint64_t intervalPublished_ = 0;
    std::uint64_t intervalDrainUs_ = 0;
    std::uint64_t intervalDrains_ = 0;
    std::uint64_t queueHighWater_ = 0;
    std::uint64_t sampleGaps_ = 0;
    std::uint64_t maxLagMs_ = 0;
    std::uint64_t reporterWakes_ = 0;
    std::uint64_t reporterDrainUs_ = 0;
    std::int64_t lastSampleNs_ = 0;
    std::int64_t lastAnchorNs_ = 0;
    bool lateReported_ = false;
    std::uint8_t lastRoute_ = 0;
    std::size_t sampleCount_ = 0;
    std::size_t sampleNext_ = 0;

    // Reporter wake/dispatch handshake.
    std::mutex wakeMutex_;
    std::condition_variable wakeCv_;
    std::condition_variable flushedCv_;
    bool stopping_ = false;
    std::uint64_t flushRequestedCount_ = 0;
    std::uint64_t flushedCount_ = 0;
    std::thread thread_;

    char bootId_[17] = {};
    std::atomic<const char*> mode_{"production"};
};

// The process recorder: started before the app accepts commands and outliving
// every session. Never destroyed (a static destructor may still record).
Recorder& recorder();

// Total recorder storage in bytes (resident, fixed capacities).
std::size_t recorderStorageBytes() noexcept;

} // namespace platform

// The one producer spelling for frame-thread call sites: a level/gate check and
// a fixed-record push, nothing else. There is no format string to evaluate.
#define SILO_EVENT(code, ...) \
    ::platform::recorder().record(::platform::ProducerSlot::Frame, code __VA_OPT__(, ) __VA_ARGS__)

#define SILO_EVENT_FROM(slot, code, ...) \
    ::platform::recorder().record(slot, code __VA_OPT__(, ) __VA_ARGS__)
