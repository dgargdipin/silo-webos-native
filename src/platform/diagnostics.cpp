#include "platform/diagnostics.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <random>

namespace platform {

namespace {

constexpr const char* kLevelNames[] = {"trace", "debug", "info", "warn", "error", "fatal"};
constexpr const char* kSubsystemNames[] = {"app",    "session", "core",    "io",    "pipeline",
                                          "subtitle", "ui",    "state",   "ether"};
constexpr const char* kEvidenceNames[] = {"observed", "derived", "inferred", "unknown"};
constexpr const char* kProducerNames[] = {"frame", "http", "io",
                                          "pipeline", "subtitle", "session", "recorder"};
constexpr const char* kRouteNames[] = {"none",   "hello",       "shell",  "sources",
                                       "add-source", "player",  "spike",  "home",
                                       "detail"};
constexpr const char* kFramePhaseNames[] = {"none",     "input",    "sessionTick",
                                            "commandApply", "subtitleStop", "mediaClose",
                                            "pipelineUnload", "pipelineReload", "render",
                                            "capture",  "swap"};

// Code -> (name, subsystem). A code cannot change subsystem without changing
// here, so an event never drifts owners.
struct CodeEntry {
    EventCode code;
    const char* name;
    Subsystem subsystem;
};

constexpr CodeEntry kCodes[] = {
    {EventCode::AppBoot, "app.boot", Subsystem::App},
    {EventCode::AppSurfaceReady, "app.surface.ready", Subsystem::Ui},
    {EventCode::AppSurfaceFailed, "app.surface.failed", Subsystem::Ui},
    {EventCode::AppFontLoaded, "app.font.loaded", Subsystem::Ui},
    {EventCode::AppFontFallback, "app.font.fallback", Subsystem::Ui},
    {EventCode::AppFrameLoopStarted, "app.frame_loop.started", Subsystem::App},
    {EventCode::AppFrameProgressLate, "app.frame_progress.late", Subsystem::App},
    {EventCode::AppFrameProgressRecovered, "app.frame_progress.recovered", Subsystem::App},
    {EventCode::AppCloseRequested, "app.close.requested", Subsystem::App},
    {EventCode::AppCloseCompleted, "app.close.completed", Subsystem::App},
    {EventCode::AppCloseIncomplete, "app.close.incomplete", Subsystem::App},
    {EventCode::DebugApiListening, "debugapi.listening", Subsystem::App},
    {EventCode::DebugApiDisabled, "debugapi.disabled", Subsystem::App},
    {EventCode::DebugApiBindFailed, "debugapi.bind_failed", Subsystem::App},
    {EventCode::DebugApiStopped, "debugapi.stopped", Subsystem::App},
    {EventCode::RecorderProducerDrop, "recorder.producer_drop", Subsystem::Core},
    {EventCode::InputReceived, "input.received", Subsystem::App},
    {EventCode::CommandAdmitted, "command.admitted", Subsystem::App},
    {EventCode::CommandRejected, "command.rejected", Subsystem::App},
    {EventCode::CommandApplyStarted, "command.apply.started", Subsystem::App},
    {EventCode::CommandCompleted, "command.completed", Subsystem::App},
    {EventCode::CommandCancelled, "command.cancelled", Subsystem::App},
    {EventCode::UiRouteChanged, "ui.route.changed", Subsystem::Ui},
    {EventCode::UiOpenPending, "ui.open.pending", Subsystem::Ui},
    {EventCode::UiOpenCancelled, "ui.open.cancelled", Subsystem::Ui},
    {EventCode::UiOpenTimedOut, "ui.open.timed_out", Subsystem::Ui},
    {EventCode::UiPlaybackNotice, "ui.playback.notice", Subsystem::Ui},
    {EventCode::SessionOpenRequested, "session.open.requested", Subsystem::Session},
    {EventCode::SessionOpenFailed, "session.open.failed", Subsystem::Session},
    {EventCode::SessionPhaseChanged, "session.phase.changed", Subsystem::Session},
    {EventCode::SessionStopStarted, "session.stop.started", Subsystem::Session},
    {EventCode::SessionStopCompleted, "session.stop.completed", Subsystem::Session},
    {EventCode::SessionStopFailed, "session.stop.failed", Subsystem::Session},
    {EventCode::SessionTerminal, "session.terminal", Subsystem::Session},
    {EventCode::StateDirResolved, "state.dir.resolved", Subsystem::State},
    {EventCode::StateSourcesApplied, "state.sources.applied", Subsystem::State},
    {EventCode::StateSourcesSessionOnly, "state.sources.session_only", Subsystem::State},
    {EventCode::StateSourcesRejected, "state.sources.rejected", Subsystem::State},
    {EventCode::SubtitleStopStarted, "subtitle.stop.started", Subsystem::Subtitle},
    {EventCode::SubtitleStopCompleted, "subtitle.stop.completed", Subsystem::Subtitle},
    {EventCode::IoCloseStarted, "io.close.started", Subsystem::Io},
    {EventCode::IoCloseCompleted, "io.close.completed", Subsystem::Io},
    {EventCode::PipelineUnloadStarted, "pipeline.unload.started", Subsystem::Pipeline},
    {EventCode::PipelineUnloadCompleted, "pipeline.unload.completed", Subsystem::Pipeline},
    {EventCode::PipelineReloadStarted, "pipeline.reload.started", Subsystem::Pipeline},
    {EventCode::PipelineReloadCompleted, "pipeline.reload.completed", Subsystem::Pipeline},
    {EventCode::FrameBudgetSummary, "frame.budget.summary", Subsystem::Core},
};

const CodeEntry* findCode(EventCode code) noexcept {
    for (const CodeEntry& entry : kCodes)
        if (entry.code == code) return &entry;
    return nullptr;
}

std::int64_t steadyNs() noexcept {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

std::int64_t wallMs() noexcept {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

constexpr std::uint8_t kCriticalFlag = 1u << 0;

} // namespace

const char* levelName(Level level) noexcept {
    const auto index = static_cast<std::size_t>(level);
    return index < std::size(kLevelNames) ? kLevelNames[index] : "?";
}

const char* subsystemName(Subsystem subsystem) noexcept {
    const auto index = static_cast<std::size_t>(subsystem);
    return index < std::size(kSubsystemNames) ? kSubsystemNames[index] : "?";
}

const char* evidenceName(Evidence evidence) noexcept {
    const auto index = static_cast<std::size_t>(evidence);
    return index < std::size(kEvidenceNames) ? kEvidenceNames[index] : "unknown";
}

const char* producerName(ProducerSlot slot) noexcept {
    const auto index = static_cast<std::size_t>(slot);
    return index < std::size(kProducerNames) ? kProducerNames[index] : "?";
}

const char* routeName(RouteId route) noexcept {
    const auto index = static_cast<std::size_t>(route);
    return index < std::size(kRouteNames) ? kRouteNames[index] : "?";
}

const char* framePhaseName(FramePhase phase) noexcept {
    const auto index = static_cast<std::size_t>(phase);
    return index < std::size(kFramePhaseNames) ? kFramePhaseNames[index] : "?";
}

const char* eventCodeName(EventCode code) noexcept {
    const CodeEntry* entry = findCode(code);
    return entry ? entry->name : "unknown";
}

Subsystem eventSubsystem(EventCode code) noexcept {
    const CodeEntry* entry = findCode(code);
    return entry ? entry->subsystem : Subsystem::Core;
}

// ---- producer handoff ------------------------------------------------------

bool Recorder::EventQueue::tryPush(const EventRecord& record) noexcept {
    const std::size_t head = head_.load(std::memory_order_relaxed);
    const std::size_t next = (head + 1) % kQueueCapacity;
    if (next == tail_.load(std::memory_order_acquire)) {
        // Full: refuse and count. A stalled reporter must never stall a frame.
        dropped_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    slots_[head] = record;
    head_.store(next, std::memory_order_release);
    return true;
}

bool Recorder::EventQueue::tryPop(EventRecord& out) noexcept {
    const std::size_t tail = tail_.load(std::memory_order_relaxed);
    if (tail == head_.load(std::memory_order_acquire)) return false;
    out = slots_[tail];
    tail_.store((tail + 1) % kQueueCapacity, std::memory_order_release);
    return true;
}

std::size_t Recorder::EventQueue::size() const noexcept {
    const std::size_t head = head_.load(std::memory_order_acquire);
    const std::size_t tail = tail_.load(std::memory_order_acquire);
    return head >= tail ? head - tail : kQueueCapacity - tail + head;
}

// ---- recorder --------------------------------------------------------------

Recorder::Recorder()
    : events_(kEventCapacity),
      critical_(kCriticalCapacity),
      samples_(kSampleCapacity) {
    // Opaque per-boot identity: not a secret, only a way to tell two runs apart.
    std::random_device device;
    const std::uint64_t random = (static_cast<std::uint64_t>(device()) << 32) ^ device();
    const std::uint64_t mixed = random ^ static_cast<std::uint64_t>(steadyNs());
    std::snprintf(bootId_, sizeof(bootId_), "%016llx",
                  static_cast<unsigned long long>(mixed));

    const std::int64_t now = steadyNs();
    heartbeatNs_.store(now, std::memory_order_relaxed);
    lastSampleNs_ = now;
    lastAnchorNs_ = now;
    appendAnchor(now);
    thread_ = std::thread([this] { run(); });
}

Recorder::~Recorder() {
    {
        std::lock_guard<std::mutex> lock(wakeMutex_);
        stopping_ = true;
    }
    wakeCv_.notify_all();
    if (thread_.joinable()) thread_.join();
}

bool Recorder::record(ProducerSlot slot, EventCode code, const EventFields& fields) noexcept {
    attempted_.fetch_add(1, std::memory_order_relaxed);
    // Mandatory channel (info and above) is never gated; trace/debug follow the
    // detail floor. Nothing is formatted either way: the record is fixed.
    if (fields.level < Level::Info && fields.level < detailLevel_.load(std::memory_order_relaxed)) {
        suppressed_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    EventRecord record;
    record.monoNs = static_cast<std::uint64_t>(steadyNs());
    record.code = static_cast<std::uint16_t>(code);
    record.level = static_cast<std::uint8_t>(fields.level);
    record.subsystem = static_cast<std::uint8_t>(eventSubsystem(code));
    record.evidence = static_cast<std::uint8_t>(fields.evidence);
    record.producer = static_cast<std::uint8_t>(slot);
    record.routeBefore = static_cast<std::uint8_t>(fields.routeBefore);
    record.routeAfter = static_cast<std::uint8_t>(fields.routeAfter);
    record.framePhase = static_cast<std::uint8_t>(fields.framePhase);
    record.attempt = fields.attempt;
    record.segment = fields.segment;
    record.pipelineGeneration = fields.pipelineGeneration;
    record.trackRevision = fields.trackRevision;
    record.commandId = fields.commandId;
    record.a = fields.a;
    record.b = fields.b;
    if (fields.level >= Level::Warn) record.flags |= kCriticalFlag;
    const std::size_t index = static_cast<std::size_t>(slot);
    if (index >= kProducerCount) return false;
    return queues_[index].tryPush(record);
}

void Recorder::frameHeartbeat(FramePhase phase, std::uint64_t frameIndex) noexcept {
    heartbeatNs_.store(steadyNs(), std::memory_order_relaxed);
    heartbeatFrame_.store(frameIndex, std::memory_order_relaxed);
    heartbeatPhase_.store(static_cast<std::uint8_t>(phase), std::memory_order_relaxed);
}

void Recorder::setActive(bool active) noexcept {
    active_.store(active, std::memory_order_relaxed);
}

void Recorder::setDetailLevel(Level level) noexcept {
    detailLevel_.store(level, std::memory_order_relaxed);
}

Level Recorder::detailLevel() const noexcept {
    return detailLevel_.load(std::memory_order_relaxed);
}

void Recorder::setMode(const char* mode) noexcept {
    // Caller passes a string literal: the pointer is a constant for the process.
    mode_.store(mode ? mode : "production", std::memory_order_relaxed);
}

BuildInfo Recorder::build() const noexcept {
    BuildInfo info;
#ifdef SILO_VERSION
    info.version = SILO_VERSION;
#endif
#ifdef SILO_COMMIT
    info.commit = SILO_COMMIT;
#endif
#ifdef SILO_DIRTY
    info.dirty = SILO_DIRTY;
#endif
#ifdef SILO_HAVE_FFMPEG
    info.ffmpeg = true;
#endif
#ifdef SILO_HAVE_LIBASS
    info.libass = true;
#endif
    info.mode = mode_.load(std::memory_order_relaxed);
    return info;
}

// ---- reporter --------------------------------------------------------------

void Recorder::run() {
    std::unique_lock<std::mutex> lock(wakeMutex_);
    std::int64_t lastDrainNs = 0;
    for (;;) {
        // A flush() asks for a barrier, a periodic tick for one bounded batch.
        const bool barrier = flushRequestedCount_ > flushedCount_;
        lock.unlock();
        const std::int64_t startNs = steadyNs();
        if (lastDrainNs != 0) {
            // Gap between drains: how far behind the reporter actually was.
            const std::uint64_t lagMs =
                static_cast<std::uint64_t>((startNs - lastDrainNs) / 1'000'000);
            if (lagMs > maxLagMs_) maxLagMs_ = lagMs;
        }
        lastDrainNs = startNs;
        if (barrier) drainUntilEmpty();
        else drainOnce();
        const std::uint64_t drainUs =
            static_cast<std::uint64_t>((steadyNs() - startNs) / 1000);
        ++reporterWakes_;
        reporterDrainUs_ += drainUs;
        ++intervalDrains_;
        intervalDrainUs_ += drainUs;
        lock.lock();
        markFlushed();
        wakeCv_.wait_for(lock, std::chrono::milliseconds(kReporterIntervalMs),
                         [this] { return stopping_ || flushRequestedCount_ > flushedCount_; });
        if (stopping_) break;
    }
}

void Recorder::drainOnce() {
    for (std::size_t i = 0; i < kProducerCount; ++i)
        drainQueue(static_cast<ProducerSlot>(i));

    // Producer losses are reported through the recorder's own channel on the
    // publication after they happen, never silently.
    std::uint64_t drops = 0;
    for (const EventQueue& queue : queues_) drops += queue.dropped();
    if (drops > lastDrops_) {
        EventRecord record;
        record.monoNs = static_cast<std::uint64_t>(steadyNs());
        record.code = static_cast<std::uint16_t>(EventCode::RecorderProducerDrop);
        record.level = static_cast<std::uint8_t>(Level::Warn);
        record.subsystem = static_cast<std::uint8_t>(eventSubsystem(EventCode::RecorderProducerDrop));
        record.evidence = static_cast<std::uint8_t>(Evidence::Observed);
        record.producer = static_cast<std::uint8_t>(ProducerSlot::Recorder);
        record.a = static_cast<std::int64_t>(drops);
        record.b = static_cast<std::int64_t>(drops - lastDrops_);
        record.flags |= kCriticalFlag;
        publish(record);
        lastDrops_ = drops;
    }

    const std::int64_t now = steadyNs();
    publishLateProgress(now);

    // One-second samples: independent of the event ring, so trace traffic or an
    // error burst cannot erase the last minutes of history.
    constexpr std::int64_t kIntervalNs = static_cast<std::int64_t>(kSampleIntervalMs) * 1'000'000;
    while (now - lastSampleNs_ >= kIntervalNs) {
        lastSampleNs_ += kIntervalNs;
        if (now - lastSampleNs_ >= kIntervalNs) ++sampleGaps_; // a whole second was missed
        appendSample(lastSampleNs_);
    }
    constexpr std::int64_t kAnchorNs = static_cast<std::int64_t>(kAnchorIntervalMs) * 1'000'000;
    if (now - lastAnchorNs_ >= kAnchorNs) {
        lastAnchorNs_ = now;
        appendAnchor(now);
    }
}

void Recorder::drainUntilEmpty() {
    for (int i = 0; i < 64; ++i) {
        drainOnce(); // always one pass: the heartbeat and sample views matter too
        bool pending = false;
        for (const EventQueue& queue : queues_) pending = pending || queue.size() > 0;
        if (!pending) return;
    }
}

void Recorder::drainQueue(ProducerSlot slot) {
    EventQueue& queue = queues_[static_cast<std::size_t>(slot)];
    const std::size_t depth = queue.size();
    if (depth > queueHighWater_) queueHighWater_ = depth;
    EventRecord record;
    // Bounded batch: a flood of records cannot monopolize the reporter.
    for (std::size_t i = 0; i < kQueueCapacity && queue.tryPop(record); ++i) {
        publish(record);
        ++intervalPublished_;
    }
}

void Recorder::publish(const EventRecord& record) {
    // The recorder's own records (late progress, reported losses) are attempted
    // publications too, so the accounting identity holds for every record:
    // attempted == published + producerDrops + suppressed.
    if (record.producer == static_cast<std::uint8_t>(ProducerSlot::Recorder))
        attempted_.fetch_add(1, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(historyMutex_);
    EventRecord published = record;
    published.seq = ++published_;
    events_[published_ % kEventCapacity] = published;
    if (published.flags & kCriticalFlag) critical_[published_ % kCriticalCapacity] = published;
    if (published.code == static_cast<std::uint16_t>(EventCode::UiRouteChanged))
        lastRoute_ = published.routeAfter;
}

void Recorder::publishLateProgress(std::int64_t nowNs) {
    const std::int64_t heartbeat = heartbeatNs_.load(std::memory_order_relaxed);
    const std::uint8_t phase = heartbeatPhase_.load(std::memory_order_relaxed);
    if (!active_.load(std::memory_order_relaxed)) {
        lateReported_ = false;
        return;
    }
    const std::int64_t ageMs = (nowNs - heartbeat) / 1'000'000;
    if (ageMs < kFrameLateMs) {
        if (lateReported_) {
            // One recovery event per gap, never one per tick.
            lateReported_ = false;
            EventRecord record;
            record.monoNs = static_cast<std::uint64_t>(nowNs);
            record.code = static_cast<std::uint16_t>(EventCode::AppFrameProgressRecovered);
            record.level = static_cast<std::uint8_t>(Level::Info);
            record.subsystem = static_cast<std::uint8_t>(eventSubsystem(EventCode::AppFrameProgressRecovered));
            record.evidence = static_cast<std::uint8_t>(Evidence::Observed);
            record.producer = static_cast<std::uint8_t>(ProducerSlot::Recorder);
            record.framePhase = phase;
            record.a = ageMs;
            publish(record);
        }
        return;
    }
    if (lateReported_) return; // already reported this gap
    lateReported_ = true;
    EventRecord record;
    record.monoNs = static_cast<std::uint64_t>(nowNs);
    record.code = static_cast<std::uint16_t>(EventCode::AppFrameProgressLate);
    record.level = static_cast<std::uint8_t>(Level::Warn);
    record.subsystem = static_cast<std::uint8_t>(eventSubsystem(EventCode::AppFrameProgressLate));
    record.evidence = static_cast<std::uint8_t>(Evidence::Observed);
    record.producer = static_cast<std::uint8_t>(ProducerSlot::Recorder);
    record.framePhase = phase;
    record.flags |= kCriticalFlag;
    record.a = ageMs;
    record.attempt = 0;
    publish(record);
}

void Recorder::appendSample(std::int64_t nowNs) {
    std::uint64_t drops = 0;
    for (const EventQueue& queue : queues_) drops += queue.dropped();
    Sample sample;
    sample.monoNs = static_cast<std::uint64_t>(nowNs);
    sample.intervalMs = static_cast<std::uint32_t>(kSampleIntervalMs);
    const std::int64_t heartbeat = heartbeatNs_.load(std::memory_order_relaxed);
    sample.heartbeatAgeMs = static_cast<std::uint32_t>((nowNs - heartbeat) / 1'000'000);
    sample.frame = heartbeatFrame_.load(std::memory_order_relaxed);
    sample.eventsPublished = intervalPublished_;
    sample.producerDrops = drops;
    {
        std::lock_guard<std::mutex> lock(historyMutex_);
        sample.overwritten = published_ > kEventCapacity ? published_ - kEventCapacity : 0;
    }
    sample.queueHighWater = queueHighWater_;
    sample.reporterDrainUs =
        intervalDrains_ == 0 ? 0 : static_cast<std::uint32_t>(intervalDrainUs_ / intervalDrains_);
    sample.route = lastRoute_;
    sample.phase = heartbeatPhase_.load(std::memory_order_relaxed);
    sample.frameLate = lateReported_ ? 1 : 0;
    {
        // Publication order is the ring order: samplesWithin() walks it without
        // ever re-sorting, and a wrapped ring keeps the newest 180 seconds.
        std::lock_guard<std::mutex> lock(historyMutex_);
        samples_[sampleNext_] = sample;
        sampleNext_ = (sampleNext_ + 1) % kSampleCapacity;
        if (sampleCount_ < kSampleCapacity) ++sampleCount_;
    }
    intervalPublished_ = 0;
    intervalDrains_ = 0;
    intervalDrainUs_ = 0;
    queueHighWater_ = 0;
}

void Recorder::appendAnchor(std::int64_t nowNs) {
    ClockAnchor anchor;
    anchor.monoNs = nowNs;
    anchor.utcMs = wallMs();
    std::lock_guard<std::mutex> lock(historyMutex_);
    if (anchorCount_ < kClockAnchors) {
        anchors_[anchorCount_++] = anchor;
        return;
    }
    for (std::size_t i = 1; i < kClockAnchors; ++i) anchors_[i - 1] = anchors_[i];
    anchors_[kClockAnchors - 1] = anchor;
}

void Recorder::markFlushed() { // called with wakeMutex_ held
    if (flushedCount_ >= flushRequestedCount_) return;
    flushedCount_ = flushRequestedCount_;
    flushedCv_.notify_all();
}

void Recorder::flush() {
    std::unique_lock<std::mutex> lock(wakeMutex_);
    const std::uint64_t target = ++flushRequestedCount_;
    wakeCv_.notify_all(); // a waiting reporter drains now instead of in 100 ms
    flushedCv_.wait(lock, [&] { return flushedCount_ >= target; });
}

// ---- consumer --------------------------------------------------------------

RecorderCounters Recorder::counters() const noexcept {
    RecorderCounters out;
    out.attempted = attempted_.load(std::memory_order_relaxed);
    out.suppressed = suppressed_.load(std::memory_order_relaxed);
    std::uint64_t drops = 0;
    for (const EventQueue& queue : queues_) drops += queue.dropped();
    out.producerDrops = drops;
    {
        std::lock_guard<std::mutex> lock(historyMutex_);
        out.published = published_;
        out.overwritten = published_ > kEventCapacity ? published_ - kEventCapacity : 0;
        out.criticalEvents = std::min<std::uint64_t>(published_, kCriticalCapacity);
    }
    out.sampleGaps = sampleGaps_;
    out.reporterWakes = reporterWakes_;
    out.reporterDrainUs = reporterDrainUs_;
    out.maxReporterLagMs = maxLagMs_;
    out.queueHighWater = queueHighWater_;
    out.storageBytes = recorderStorageBytes();
    return out;
}

std::size_t Recorder::eventsRange(std::uint64_t* oldestSeq, std::uint64_t* latestSeq) const {
    std::lock_guard<std::mutex> lock(historyMutex_);
    if (latestSeq) *latestSeq = published_;
    if (oldestSeq)
        *oldestSeq = published_ > kEventCapacity ? published_ - kEventCapacity + 1 : 1;
    return static_cast<std::size_t>(std::min<std::uint64_t>(published_, kEventCapacity));
}

std::size_t Recorder::eventsSince(std::uint64_t since, EventRecord* out, std::size_t max) const {
    if (out == nullptr || max == 0) return 0;
    std::lock_guard<std::mutex> lock(historyMutex_);
    const std::uint64_t last = published_;
    if (last == 0) return 0;
    const std::uint64_t firstKept = last > kEventCapacity ? last - kEventCapacity + 1 : 1;
    std::uint64_t first = since + 1;
    if (first < firstKept) first = firstKept; // retention moved on: start at the oldest kept
    if (first > last) return 0;
    const std::uint64_t available = last - first + 1;
    const std::size_t count = static_cast<std::size_t>(std::min<std::uint64_t>(available, max));
    for (std::size_t i = 0; i < count; ++i)
        out[i] = events_[(first + i) % kEventCapacity];
    return count;
}

std::size_t Recorder::criticalEvents(EventRecord* out, std::size_t max) const {
    if (out == nullptr || max == 0) return 0;
    std::lock_guard<std::mutex> lock(historyMutex_);
    const std::uint64_t last = published_;
    if (last == 0) return 0;
    const std::uint64_t firstKept =
        last > kCriticalCapacity ? last - kCriticalCapacity + 1 : 1;
    // Skip the reserved slots this boot never filled, then copy in order.
    std::size_t count = 0;
    for (std::uint64_t seq = firstKept; seq <= last && count < max; ++seq) {
        const EventRecord& record = critical_[seq % kCriticalCapacity];
        if (record.seq != seq) continue; // slot never written (ring not full yet)
        out[count++] = record;
    }
    return count;
}

std::size_t Recorder::samplesWithin(std::int64_t windowNs, Sample* out, std::size_t max) const {
    if (out == nullptr || max == 0) return 0;
    const std::int64_t cutoff = steadyNs() - windowNs;
    std::lock_guard<std::mutex> lock(historyMutex_);
    std::size_t count = 0;
    for (std::uint64_t i = 0; i < sampleCount_; ++i) {
        const std::size_t index = (sampleNext_ + kSampleCapacity - sampleCount_ + i) % kSampleCapacity;
        const Sample& sample = samples_[index];
        if (static_cast<std::int64_t>(sample.monoNs) < cutoff) continue;
        if (count >= max) break;
        out[count++] = sample;
    }
    return count;
}

std::size_t Recorder::clockAnchors(ClockAnchor* out, std::size_t max) const {
    if (out == nullptr || max == 0) return 0;
    std::lock_guard<std::mutex> lock(historyMutex_);
    const std::size_t count = std::min(anchorCount_, max);
    for (std::size_t i = 0; i < count; ++i) out[i] = anchors_[i];
    return count;
}

std::int64_t Recorder::utcMsFor(std::int64_t monoNs, bool* known) const {
    std::lock_guard<std::mutex> lock(historyMutex_);
    const ClockAnchor* found = nullptr;
    for (std::size_t i = 0; i < anchorCount_; ++i)
        if (anchors_[i].monoNs <= monoNs) found = &anchors_[i];
    if (found == nullptr) {
        if (known) *known = false;
        return 0;
    }
    if (known) *known = true;
    return found->utcMs + (monoNs - found->monoNs) / 1'000'000;
}

std::uint32_t Recorder::heartbeatAgeMs() const noexcept {
    const std::int64_t heartbeat = heartbeatNs_.load(std::memory_order_relaxed);
    if (heartbeat == 0) return 0;
    const std::int64_t age = steadyNs() - heartbeat;
    return age < 0 ? 0 : static_cast<std::uint32_t>(age / 1'000'000);
}

FramePhase Recorder::lastFramePhase() const noexcept {
    return static_cast<FramePhase>(heartbeatPhase_.load(std::memory_order_relaxed));
}

Recorder& recorder() {
    // Deliberately leaked: a static destructor may still record an event.
    static Recorder* instance = new Recorder();
    return *instance;
}

std::size_t recorderStorageBytes() noexcept {
    return Recorder::kEventCapacity * sizeof(EventRecord) +
           Recorder::kCriticalCapacity * sizeof(EventRecord) +
           Recorder::kSampleCapacity * sizeof(Sample) +
           Recorder::kProducerCount * Recorder::kQueueCapacity * sizeof(EventRecord) +
           sizeof(Recorder);
}

} // namespace platform
