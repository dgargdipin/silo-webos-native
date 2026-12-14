#include "platform/frame_metrics.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <mutex>
#include <type_traits>
#include <nlohmann/json.hpp>

#include "platform/diagnostics.hpp"

namespace platform {

const std::array<std::uint64_t, kFrameBucketCount> kFrameBucketEdgesNs = {
    100'000,        // 0.1 ms
    250'000,        // 0.25 ms
    500'000,        // 0.5 ms
    750'000,        // 0.75 ms
    1'000'000,      // 1 ms
    1'500'000,      // 1.5 ms
    2'000'000,      // 2 ms
    3'000'000,      // 3 ms
    4'000'000,      // 4 ms
    5'000'000,      // 5 ms
    6'000'000,      // 6 ms
    8'000'000,      // 8 ms
    10'000'000,     // 10 ms
    12'000'000,     // 12 ms
    14'000'000,     // 14 ms
    15'000'000,     // 15 ms
    16'000'000,     // 16 ms
    16'600'000,     // 16.6 ms budget
    18'000'000,     // 18 ms
    20'000'000,     // 20 ms
    25'000'000,     // 25 ms
    33'300'000,     // 33.3 ms (one 30 Hz frame)
    50'000'000,     // 50 ms
    100'000'000,    // 100 ms
    250'000'000,    // 250 ms
    500'000'000,    // 500 ms
    1'000'000'000,  // 1 s; last bucket is open-ended
};

static_assert(std::is_trivially_copyable_v<FrameSample>);
static_assert(std::is_trivially_copyable_v<FrameBudgetSnapshot>);

namespace {

std::size_t bucketIndex(std::uint64_t value) noexcept {
    const auto it = std::lower_bound(kFrameBucketEdgesNs.begin(), kFrameBucketEdgesNs.end(),
                                     value);
    if (it == kFrameBucketEdgesNs.end()) return kFrameBucketCount - 1;
    return static_cast<std::size_t>(it - kFrameBucketEdgesNs.begin());
}

std::uint64_t steadyNs() noexcept {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

FrameScene normalizeScene(FrameScene scene) noexcept {
    if (static_cast<std::size_t>(scene) >= kFrameSceneCount) return FrameScene::Unknown;
    return scene;
}

void accumulateSample(FrameSceneMetrics& metrics, const FrameSample& sample) noexcept {
    ++metrics.frames;
    for (std::size_t i = 0; i < kFramePhaseCount; ++i) {
        if ((sample.phaseMask & (std::uint64_t{1} << i)) == 0) continue;
        metrics.phases[i].addDuration(sample.phaseNs[i]);
    }
    const std::size_t interval = static_cast<std::size_t>(FramePhaseMetric::FrameInterval);
    if ((sample.phaseMask & (std::uint64_t{1} << interval)) != 0 &&
        sample.phaseNs[interval] > kFrameBudgetNs)
        ++metrics.overBudgetFrames;
    if (sample.hasAllocations) {
        metrics.allocatedBytes.addValue(sample.allocatedBytes);
        metrics.allocationOps.addValue(sample.allocationOps);
    }
    if (sample.hasUploads) {
        metrics.uploadBytes.addValue(sample.uploadBytes);
        metrics.uploadOps.addValue(sample.uploadOps);
    }
    if (sample.hasDraw) {
        metrics.drawRects.addValue(sample.drawRects);
        metrics.drawGlyphs.addValue(sample.drawGlyphs);
    }
}

FrameSceneSummary summarize(const FrameSceneMetrics& metrics) noexcept {
    FrameSceneSummary out;
    for (std::size_t i = 0; i < kFramePhaseCount; ++i)
        out.phases[i] = metrics.phases[i].distribution();
    out.allocatedBytes = metrics.allocatedBytes.distribution();
    out.allocationOps = metrics.allocationOps.distribution();
    out.uploadBytes = metrics.uploadBytes.distribution();
    out.uploadOps = metrics.uploadOps.distribution();
    out.drawRects = metrics.drawRects.distribution();
    out.drawGlyphs = metrics.drawGlyphs.distribution();
    out.frames = metrics.frames;
    out.overBudgetFrames = metrics.overBudgetFrames;
    out.droppedSamples = metrics.droppedSamples;
    return out;
}

constexpr std::size_t kRetainedFrameRuns = 4;

struct FrameBudgetStore {
    std::mutex mutex;
    std::array<FrameBudgetSnapshot, kRetainedFrameRuns> runs{};
    std::array<bool, kRetainedFrameRuns> used{};
    std::size_t next = 0;
    int latest = -1;
};

FrameBudgetStore& frameBudgetStore() {
    static FrameBudgetStore store;
    return store;
}

void storeLocked(FrameBudgetStore& store, const FrameBudgetSnapshot& snapshot) noexcept {
    std::size_t slot = kRetainedFrameRuns;
    for (std::size_t i = 0; i < kRetainedFrameRuns; ++i) {
        if (store.used[i] && snapshot.runId[0] != '\0' &&
            std::strncmp(store.runs[i].runId, snapshot.runId, kFrameRunIdMax) == 0) {
            slot = i;
            break;
        }
    }
    if (slot == kRetainedFrameRuns) {
        slot = store.next;
        store.next = (store.next + 1) % kRetainedFrameRuns;
    }
    store.runs[slot] = snapshot;
    store.used[slot] = true;
    store.latest = static_cast<int>(slot);
}

// JSON formatting (consumer thread only).
nlohmann::json msValue(std::uint64_t ns) {
    return static_cast<double>(ns) / 1.0e6;
}

nlohmann::json distributionJson(const FrameDistribution& distribution, bool duration) {
    if (!distribution.sampled) return nullptr;
    using nlohmann::json;
    if (duration) {
        return json{{"count", distribution.count},
                    {"minMs", msValue(distribution.min)},
                    {"meanMs", msValue(distribution.mean)},
                    {"p50Ms", msValue(distribution.p50)},
                    {"p95Ms", msValue(distribution.p95)},
                    {"p99Ms", msValue(distribution.p99)},
                    {"maxMs", msValue(distribution.max)},
                    {"overBudget", distribution.overBudget}};
    }
    return json{{"count", distribution.count},
                {"min", distribution.min},
                {"mean", distribution.mean},
                {"p50", distribution.p50},
                {"p95", distribution.p95},
                {"p99", distribution.p99},
                {"max", distribution.max}};
}

nlohmann::json sceneJson(const FrameSceneSummary& scene) {
    using nlohmann::json;
    json metrics = json::object();
    for (std::size_t i = 0; i < kFramePhaseCount; ++i) {
        const auto metric = static_cast<FramePhaseMetric>(i);
        metrics[framePhaseMetricName(metric)] = distributionJson(scene.phases[i], true);
    }
    const std::size_t interval = static_cast<std::size_t>(FramePhaseMetric::FrameInterval);
    json allocations = {{"bytes", distributionJson(scene.allocatedBytes, false)},
                        {"operations", distributionJson(scene.allocationOps, false)}};
    json uploads = {{"bytes", distributionJson(scene.uploadBytes, false)},
                    {"operations", distributionJson(scene.uploadOps, false)}};
    json draw = {{"rectangles", distributionJson(scene.drawRects, false)},
                 {"glyphs", distributionJson(scene.drawGlyphs, false)}};
    json overBudgetFrames =
        scene.phases[interval].sampled ? json(scene.overBudgetFrames) : json(nullptr);
    return json{{"frames", scene.frames},
                {"overBudgetFrames", std::move(overBudgetFrames)},
                {"droppedSamples", scene.droppedSamples},
                {"metrics", std::move(metrics)},
                {"allocations", std::move(allocations)},
                {"uploads", std::move(uploads)},
                {"draw", std::move(draw)}};
}

nlohmann::json scenesJson(const std::array<FrameSceneSummary, kFrameSceneCount>& scenes) {
    nlohmann::json out = nlohmann::json::object();
    for (std::size_t i = 0; i < kFrameSceneCount; ++i) {
        if (scenes[i].frames == 0) continue;
        out[frameSceneName(static_cast<FrameScene>(i))] = sceneJson(scenes[i]);
    }
    return out;
}

nlohmann::json runIdJson(const FrameBudgetSnapshot& snapshot) {
    if (snapshot.runId[0] == '\0') return nullptr;
    return std::string(snapshot.runId);
}

bool hasInterval(const FrameBudgetSnapshot& snapshot) {
    const std::size_t interval = static_cast<std::size_t>(FramePhaseMetric::FrameInterval);
    for (const FrameSceneSummary& scene : snapshot.whole)
        if (scene.phases[interval].sampled) return true;
    return false;
}

std::uint64_t overBudgetFrames(const FrameBudgetSnapshot& snapshot) {
    std::uint64_t total = 0;
    for (const FrameSceneSummary& scene : snapshot.whole) total += scene.overBudgetFrames;
    return total;
}

} // namespace

const char* frameSceneName(FrameScene scene) noexcept {
    switch (scene) {
        case FrameScene::Unknown: return "unknown";
        case FrameScene::EmptyHome: return "empty-home";
        case FrameScene::Rail: return "rail";
        case FrameScene::FilmHudHidden: return "film-hud-hidden";
        case FrameScene::Hud: return "hud";
        case FrameScene::Chapters: return "chapters";
        case FrameScene::TrackList: return "track-list";
        case FrameScene::DenseAss: return "dense-ass";
        case FrameScene::Spike: return "spike";
        case FrameScene::Sources: return "sources";
        case FrameScene::Detail: return "detail";
        case FrameScene::Search: return "search";
        case FrameScene::AddSource: return "add-source";
        case FrameScene::Count: break;
    }
    return "unknown";
}

const char* framePhaseMetricName(FramePhaseMetric metric) noexcept {
    switch (metric) {
        case FramePhaseMetric::DispatchWait: return "dispatchWait";
        case FramePhaseMetric::SessionTick: return "sessionTick";
        case FramePhaseMetric::StateAdoption: return "stateAdoption";
        case FramePhaseMetric::CommandApply: return "commandApply";
        case FramePhaseMetric::HudLayout: return "hudLayout";
        case FramePhaseMetric::GlyphUpload: return "glyphUpload";
        case FramePhaseMetric::SubtitleUpload: return "subtitleUpload";
        case FramePhaseMetric::Render: return "render";
        case FramePhaseMetric::DiagnosticsPublish: return "diagnosticsPublish";
        case FramePhaseMetric::Capture: return "capture";
        case FramePhaseMetric::Swap: return "swap";
        case FramePhaseMetric::FrameInterval: return "frameInterval";
        case FramePhaseMetric::Count: break;
    }
    return "unknown";
}

void FrameHistogram::addValue(std::uint64_t value) noexcept {
    const std::size_t index = bucketIndex(value);
    if (buckets[index] != UINT32_MAX) ++buckets[index];
    if (count == 0) {
        min = value;
        max = value;
    } else {
        if (value < min) min = value;
        if (value > max) max = value;
    }
    ++count;
    sum += value;
}

void FrameHistogram::addDuration(std::uint64_t ns) noexcept {
    addValue(ns);
    if (ns > kFrameBudgetNs) ++overBudget;
}

std::uint64_t FrameHistogram::mean() const noexcept {
    return count == 0 ? 0 : sum / count;
}

std::uint64_t FrameHistogram::percentile(std::uint32_t percent) const noexcept {
    if (count == 0 || percent == 0) return 0;
    if (percent > 100) percent = 100;
    const std::uint64_t rank = (count * percent + 99) / 100;
    std::uint64_t cumulative = 0;
    for (std::size_t i = 0; i < kFrameBucketCount; ++i) {
        cumulative += buckets[i];
        if (cumulative >= rank) return kFrameBucketEdgesNs[i];
    }
    return max;
}

FrameDistribution FrameHistogram::distribution() const noexcept {
    FrameDistribution out;
    if (count == 0) return out;
    out.sampled = true;
    out.count = count;
    out.overBudget = overBudget;
    out.min = min;
    out.max = max;
    out.mean = mean();
    out.p50 = percentile(50);
    out.p95 = percentile(95);
    out.p99 = percentile(99);
    return out;
}

void FrameMetrics::startRun(const char* runId, std::uint64_t startFrame) noexcept {
    std::memset(runId_, 0, sizeof(runId_));
    if (runId != nullptr) {
        std::size_t i = 0;
        for (; i + 1 < kFrameRunIdMax && runId[i] != '\0'; ++i) runId_[i] = runId[i];
        runId_[i] = '\0';
    }
    whole_ = {};
    ring_ = {};
    ringCount_ = 0;
    ringNext_ = 0;
    droppedSamples_ = 0;
    frames_ = 0;
    startFrame_ = startFrame;
    endFrame_ = startFrame;
    lastScene_ = FrameScene::Unknown;
}

void FrameMetrics::record(const FrameSample& sample) noexcept {
    const FrameScene scene = normalizeScene(sample.scene);
    FrameSample stored = sample;
    stored.scene = scene;
    if (ringCount_ == kFrameRollingWindow) {
        const FrameScene evicted = normalizeScene(ring_[ringNext_].scene);
        ++droppedSamples_;
        ++whole_[static_cast<std::size_t>(evicted)].droppedSamples;
    }
    ring_[ringNext_] = stored;
    ringNext_ = (ringNext_ + 1) % kFrameRollingWindow;
    if (ringCount_ < kFrameRollingWindow) ++ringCount_;
    if (frames_ == 0 && startFrame_ == 0) startFrame_ = stored.frame;
    endFrame_ = stored.frame;
    ++frames_;
    lastScene_ = scene;
    accumulateSample(whole_[static_cast<std::size_t>(scene)], stored);
}

FrameBudgetSnapshot FrameMetrics::snapshot() const noexcept {
    FrameBudgetSnapshot out;
    std::memcpy(out.runId, runId_, sizeof(out.runId));
    out.startFrame = startFrame_;
    out.endFrame = endFrame_;
    out.frames = frames_;
    out.droppedSamples = droppedSamples_;
    out.publishedMonoNs = steadyNs();
    out.lastScene = lastScene_;
    for (std::size_t i = 0; i < kFrameSceneCount; ++i) out.whole[i] = summarize(whole_[i]);
    out.rollingSamples = static_cast<std::uint32_t>(ringCount_);
    if (ringCount_ == 0) return out;
    const std::size_t start = ringCount_ == kFrameRollingWindow ? ringNext_ : 0;
    for (std::size_t i = 0; i < ringCount_; ++i) {
        const FrameSample& sample = ring_[(start + i) % kFrameRollingWindow];
        if (i == 0) out.rollingStartFrame = sample.frame;
        out.rollingEndFrame = sample.frame;
    }
    for (std::size_t sceneIndex = 0; sceneIndex < kFrameSceneCount; ++sceneIndex) {
        FrameSceneMetrics accumulator;
        for (std::size_t i = 0; i < ringCount_; ++i) {
            const FrameSample& sample = ring_[(start + i) % kFrameRollingWindow];
            if (static_cast<std::size_t>(normalizeScene(sample.scene)) != sceneIndex) continue;
            accumulateSample(accumulator, sample);
        }
        if (accumulator.frames > 0) out.rolling[sceneIndex] = summarize(accumulator);
    }
    return out;
}

bool FrameMetrics::publish(bool emitSummaryEvent) const noexcept {
    FrameBudgetSnapshot snapshot = this->snapshot();
    {
        FrameBudgetStore& store = frameBudgetStore();
        std::unique_lock<std::mutex> lock(store.mutex, std::try_to_lock);
        if (!lock.owns_lock()) return false;
        storeLocked(store, snapshot);
    }
    if (emitSummaryEvent) {
        recorder().record(ProducerSlot::Frame, EventCode::FrameBudgetSummary,
                          {.a = static_cast<std::int64_t>(snapshot.frames),
                           .b = static_cast<std::int64_t>(overBudgetFrames(snapshot))});
    }
    return true;
}

FrameMetrics& frameMetrics() noexcept {
    static FrameMetrics metrics;
    return metrics;
}

void publishFrameBudgetSnapshot(const FrameBudgetSnapshot& snapshot) noexcept {
    FrameBudgetStore& store = frameBudgetStore();
    std::lock_guard<std::mutex> lock(store.mutex);
    storeLocked(store, snapshot);
}

bool lookupFrameBudget(const char* runId, FrameBudgetSnapshot& out) noexcept {
    if (runId == nullptr || runId[0] == '\0') return false;
    FrameBudgetStore& store = frameBudgetStore();
    std::lock_guard<std::mutex> lock(store.mutex);
    for (std::size_t i = 0; i < kRetainedFrameRuns; ++i) {
        if (!store.used[i]) continue;
        if (std::strncmp(store.runs[i].runId, runId, kFrameRunIdMax) != 0) continue;
        out = store.runs[i];
        return true;
    }
    return false;
}

bool latestFrameBudget(FrameBudgetSnapshot& out) noexcept {
    FrameBudgetStore& store = frameBudgetStore();
    std::lock_guard<std::mutex> lock(store.mutex);
    if (store.latest < 0 || !store.used[static_cast<std::size_t>(store.latest)]) return false;
    out = store.runs[static_cast<std::size_t>(store.latest)];
    return true;
}

std::string frameBudgetJson(const FrameBudgetSnapshot& snapshot, int requestedSeconds) {
    using nlohmann::json;
    const bool intervalSampled = hasInterval(snapshot);
    const json totalOver =
        intervalSampled ? json(overBudgetFrames(snapshot)) : json(nullptr);
    json window = {{"startFrame", snapshot.startFrame},
                   {"endFrame", snapshot.endFrame},
                   {"frames", snapshot.frames},
                   {"overBudgetFrames", totalOver},
                   {"droppedSamples", snapshot.droppedSamples},
                   {"scenes", scenesJson(snapshot.whole)}};
    json rolling = {
        {"samples", snapshot.rollingSamples},
        {"startFrame", snapshot.rollingSamples > 0 ? json(snapshot.rollingStartFrame)
                                                   : json(nullptr)},
        {"endFrame", snapshot.rollingSamples > 0 ? json(snapshot.rollingEndFrame)
                                                 : json(nullptr)},
        {"scenes", scenesJson(snapshot.rolling)}};
    json out = {{"schemaVersion", 1},
                {"run", runIdJson(snapshot)},
                {"requestedSeconds", requestedSeconds > 0 ? json(requestedSeconds)
                                                          : json(nullptr)},
                {"startFrame", snapshot.startFrame},
                {"endFrame", snapshot.endFrame},
                {"frames", snapshot.frames},
                {"budgetMs", 16.6},
                {"overBudgetFrames", totalOver},
                {"droppedSamples", snapshot.droppedSamples},
                {"rollingSamples", snapshot.rollingSamples},
                {"lastScene", frameSceneName(snapshot.lastScene)},
                {"publishedMonoNs", std::to_string(snapshot.publishedMonoNs)},
                {"window", std::move(window)},
                {"rolling", std::move(rolling)}};
    return out.dump();
}

std::string frameBudgetPlayerJson(const FrameBudgetSnapshot& snapshot) {
    using nlohmann::json;
    const bool intervalSampled = hasInterval(snapshot);
    json out = {
        {"run", runIdJson(snapshot)},
        {"startFrame", snapshot.startFrame},
        {"endFrame", snapshot.endFrame},
        {"frames", snapshot.frames},
        {"budgetMs", 16.6},
        {"overBudgetFrames", intervalSampled ? json(overBudgetFrames(snapshot)) : json(nullptr)},
        {"droppedSamples", snapshot.droppedSamples},
        {"lastScene", frameSceneName(snapshot.lastScene)},
        {"publishedMonoNs", std::to_string(snapshot.publishedMonoNs)},
        {"scenes", scenesJson(snapshot.whole)}};
    return out.dump();
}

} // namespace platform
