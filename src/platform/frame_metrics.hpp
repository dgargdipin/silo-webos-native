#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

// Frame-budget measurement (Astra item 11, first step): fixed-size,
// allocation-free counters around every frame phase, published as bounded
// histograms per scene plus a rolling 120-sample window and a whole-run
// summary. The frame thread records fixed structs only; JSON is produced by
// the consumer (debug API / state serialization), never on the frame path.
//
// A metric that was not sampled in a scene publishes null, never 0: 0 ms means
// the work was measured and took no time, not that nobody measured it.

namespace platform {

inline constexpr std::uint64_t kFrameBudgetNs = 16'600'000; // 16.6 ms target
inline constexpr std::size_t kFrameRollingWindow = 120;
inline constexpr std::size_t kFrameBucketCount = 27;
inline constexpr std::size_t kFrameRunIdMax = 48;

// Upper edges of the fixed histogram buckets, in nanoseconds. The last bucket
// is open-ended; the exact max is kept separately.
extern const std::array<std::uint64_t, kFrameBucketCount> kFrameBucketEdgesNs;

enum class FrameScene : std::uint8_t {
    Unknown = 0,
    EmptyHome,
    Rail,
    FilmHudHidden,
    Hud,
    Chapters,
    TrackList,
    DenseAss,
    Spike,
    Sources,
    Detail,
    Search,
    AddSource,
    Count,
};
const char* frameSceneName(FrameScene scene) noexcept;

enum class FramePhaseMetric : std::uint8_t {
    DispatchWait = 0,
    SessionTick,
    StateAdoption,
    CommandApply,
    HudLayout,
    GlyphUpload,
    SubtitleUpload,
    Render,
    DiagnosticsPublish,
    Capture,
    Swap,
    FrameInterval,
    Count,
};
const char* framePhaseMetricName(FramePhaseMetric metric) noexcept;

inline constexpr std::size_t kFrameSceneCount = static_cast<std::size_t>(FrameScene::Count);
inline constexpr std::size_t kFramePhaseCount = static_cast<std::size_t>(FramePhaseMetric::Count);

struct FrameDistribution {
    bool sampled = false;
    std::uint64_t count = 0;
    std::uint64_t overBudget = 0;
    std::uint64_t min = 0;
    std::uint64_t max = 0;
    std::uint64_t mean = 0;
    std::uint64_t p50 = 0;
    std::uint64_t p95 = 0;
    std::uint64_t p99 = 0;
};

// Fixed bucket histogram: exact count/sum/min/max plus percentiles computed
// from the bucket counts. No vector, no sort, no allocation.
struct FrameHistogram {
    std::array<std::uint32_t, kFrameBucketCount> buckets{};
    std::uint64_t count = 0;
    std::uint64_t overBudget = 0;
    std::uint64_t sum = 0;
    std::uint64_t min = 0;
    std::uint64_t max = 0;

    // Counts/bytes/draw work: no 16.6 ms comparison.
    void addValue(std::uint64_t value) noexcept;
    // Timed phase: also counts samples strictly above the 16.6 ms budget.
    void addDuration(std::uint64_t ns) noexcept;
    std::uint64_t mean() const noexcept;
    // `percent` in 1..100; nearest-rank from bucket cumulative counts.
    std::uint64_t percentile(std::uint32_t percent) const noexcept;
    FrameDistribution distribution() const noexcept;
};

// What the frame thread records for one frame. Fixed layout, trivially
// copyable; `phaseMask` marks the phases actually sampled this frame.
struct FrameSample {
    std::uint64_t frame = 0;
    std::array<std::uint64_t, kFramePhaseCount> phaseNs{};
    std::uint64_t phaseMask = 0;
    std::uint64_t allocatedBytes = 0;
    std::uint64_t allocationOps = 0;
    std::uint64_t uploadBytes = 0;
    std::uint64_t uploadOps = 0;
    std::uint64_t drawRects = 0;
    std::uint64_t drawGlyphs = 0;
    FrameScene scene = FrameScene::Unknown;
    bool hasAllocations = false;
    bool hasUploads = false;
    bool hasDraw = false;
};

inline void frameSampleAddPhase(FrameSample& sample, FramePhaseMetric metric,
                                std::uint64_t ns) noexcept {
    const std::size_t index = static_cast<std::size_t>(metric);
    if (index >= kFramePhaseCount) return;
    sample.phaseNs[index] += ns;
    sample.phaseMask |= (std::uint64_t{1} << index);
}

// One scene's live accumulation (private to FrameMetrics); the published
// snapshot carries the same shape with precomputed distributions.
struct FrameSceneMetrics {
    std::array<FrameHistogram, kFramePhaseCount> phases{};
    FrameHistogram allocatedBytes{};
    FrameHistogram allocationOps{};
    FrameHistogram uploadBytes{};
    FrameHistogram uploadOps{};
    FrameHistogram drawRects{};
    FrameHistogram drawGlyphs{};
    std::uint64_t frames = 0;
    std::uint64_t overBudgetFrames = 0;
    std::uint64_t droppedSamples = 0;
};

struct FrameSceneSummary {
    std::array<FrameDistribution, kFramePhaseCount> phases{};
    FrameDistribution allocatedBytes{};
    FrameDistribution allocationOps{};
    FrameDistribution uploadBytes{};
    FrameDistribution uploadOps{};
    FrameDistribution drawRects{};
    FrameDistribution drawGlyphs{};
    std::uint64_t frames = 0;
    std::uint64_t overBudgetFrames = 0;
    std::uint64_t droppedSamples = 0;
};

// Immutable published snapshot: objects, never pointers into live frame state.
struct FrameBudgetSnapshot {
    char runId[kFrameRunIdMax] = {};
    std::uint64_t startFrame = 0;
    std::uint64_t endFrame = 0;
    std::uint64_t frames = 0;
    std::uint64_t droppedSamples = 0;
    std::uint64_t publishedMonoNs = 0;
    std::uint64_t rollingStartFrame = 0;
    std::uint64_t rollingEndFrame = 0;
    std::uint32_t rollingSamples = 0;
    FrameScene lastScene = FrameScene::Unknown;
    std::array<FrameSceneSummary, kFrameSceneCount> whole{};
    std::array<FrameSceneSummary, kFrameSceneCount> rolling{};
};

class FrameMetrics {
public:
    // Clears the run (whole-window counters, ring, drops) and pins its id.
    void startRun(const char* runId, std::uint64_t startFrame = 0) noexcept;
    // Frame-thread record path: fixed copies and integer math, no allocation.
    void record(const FrameSample& sample) noexcept;
    const char* runId() const noexcept { return runId_; }
    std::uint64_t framesRecorded() const noexcept { return frames_; }
    // Builds the immutable snapshot (whole summary from live counters; the
    // rolling summary is recomputed from the bounded ring).
    FrameBudgetSnapshot snapshot() const noexcept;
    // Copies a snapshot into the process-wide published store read by HTTP
    // workers. Returns false when an HTTP reader holds the store lock.
    bool publish(bool emitSummaryEvent = false) const noexcept;

private:
    char runId_[kFrameRunIdMax] = {};
    std::array<FrameSceneMetrics, kFrameSceneCount> whole_{};
    std::array<FrameSample, kFrameRollingWindow> ring_{};
    std::size_t ringCount_ = 0;
    std::size_t ringNext_ = 0;
    std::uint64_t droppedSamples_ = 0;
    std::uint64_t frames_ = 0;
    std::uint64_t startFrame_ = 0;
    std::uint64_t endFrame_ = 0;
    FrameScene lastScene_ = FrameScene::Unknown;
};

// Process-wide instance the frame loop records into.
FrameMetrics& frameMetrics() noexcept;

// Process-wide bounded history of published snapshots (last 4 runs).
void publishFrameBudgetSnapshot(const FrameBudgetSnapshot& snapshot) noexcept;
bool lookupFrameBudget(const char* runId, FrameBudgetSnapshot& out) noexcept;
bool latestFrameBudget(FrameBudgetSnapshot& out) noexcept;

// Consumer-side JSON (never called on the frame thread).
std::string frameBudgetJson(const FrameBudgetSnapshot& snapshot, int requestedSeconds);
std::string frameBudgetPlayerJson(const FrameBudgetSnapshot& snapshot);

} // namespace platform
