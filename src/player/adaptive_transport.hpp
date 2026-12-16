#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace player {

// Adaptive two-lane range transport policy (owner ruling 2026-12-14 §1,
// implementation ruling §2, end-to-end ruling §5.3). This class is pure: it
// performs no I/O, takes every fact as an input and makes every decision from
// observed evidence. The strict RangeAvio owns the connections and feeds it.
//
// Invariants:
//   - Every attempt starts single-lane; lane 2 only opens after the strict
//     pinned-identity guard, three clean sequential windows, two eligible
//     two-second single-lane samples, real read demand, sustained need and
//     room for both windows in the shared RAM cache ceiling.
//   - Lane 2 is kept only after two eligible comparable two-second dual-lane
//     samples show >=15% more contiguous validated goodput with no worse
//     first-hole wait and no added rebuffering.
//   - Incomparable samples park lane 2 without recording a win or loss.
//   - A comparable failure locks the attempt to one lane for its whole life;
//     seek/renewal/token rotation never reopen a locked attempt.
//   - Single override disables lane 2 completely.
enum class TransportMode { Auto, Single };

const char* transportModeName(TransportMode mode);

inline constexpr int64_t kAdaptiveWindowBytes = 2LL * 1024 * 1024;
// Provisional shared RAM ceiling from the owner ruling: reservations,
// out-of-order windows and retained bytes are counted together. No flash spill.
inline constexpr int64_t kAdaptiveSharedCacheCeilingBytes = 120LL * 1024 * 1024;
inline constexpr int64_t kAdaptiveLowWaterBytes = 4LL * 1024 * 1024;
inline constexpr int kAdaptiveCleanSequentialWindows = 3;
inline constexpr int kAdaptiveSingleLaneSamplesRequired = 2;
inline constexpr int kAdaptiveDualLaneSamplesRequired = 2;
inline constexpr int64_t kAdaptiveSampleDurationNs = 2LL * 1000 * 1000 * 1000;
inline constexpr double kAdaptiveDemandHeadroomFactor = 1.25;
inline constexpr double kAdaptiveKeepImprovementFactor = 1.15;
inline constexpr int64_t kAdaptiveBackoffBaseMs = 200;
inline constexpr int64_t kAdaptiveBackoffCapMs = 1600;

class AdaptiveTransportPolicy {
public:
    enum class State { Disabled, Parked, Parallel, Backoff, Locked };

    struct Context {
        // Real read demand only: paused/seeking/near-EOF/renewal/cache-full
        // intervals never qualify or sample.
        bool readDemandActive = false;
        bool paused = false;
        bool seeking = false;
        bool nearEof = false;
        bool renewing = false;
        bool cacheFull = false;
        // Genuine schedulable read demand and reservation headroom at each
        // width. Wall time only qualifies while both are true; idle waiting on
        // an already-filled single-lane successor or a full dual-lane lookup
        // is not a slow transport and must not make a healthy reader look so.
        bool singleWidthSchedulable = true;
        bool dualWidthHeadroom = true;
        double estimatedForwardDemandBytesPerSecond = 0.0;
        int64_t runwayBytes = 0;
        int64_t lowWaterBytes = kAdaptiveLowWaterBytes;
        uint64_t cacheUsedBytes = 0; // reservations + out-of-order + retained
        uint64_t windowBytes = static_cast<uint64_t>(kAdaptiveWindowBytes);
        // Matched windows compare samples taken at the same lookahead depth
        // and target window size; different values park without a win/loss.
        int lookaheadDepthWindows = 4;
    };

    struct Sample {
        double goodputBytesPerSecond = 0.0;
        int64_t firstHoleWaitNs = 0;
        uint64_t rebuffers = 0;
        int64_t activeNs = 0;
        // Matched depth/target metadata (see Context).
        int lookaheadDepthWindows = 0;
        uint64_t windowBytes = 0;
    };

    struct Snapshot {
        TransportMode mode = TransportMode::Auto;
        bool eligible = false;
        State state = State::Disabled;
        std::string laneState = "single";
        bool parallelReadActive = false;
        std::string parallelReadLabel; // only "Parallel read active" when active
        double observedBytesPerSecond = 0.0;
        double singleLaneSampleBytesPerSecond = 0.0;
        double dualLaneSampleBytesPerSecond = 0.0;
        uint64_t singleLaneSamples = 0;
        uint64_t dualLaneSamples = 0;
        uint64_t cleanSequentialWindows = 0;
        uint64_t lane2Opens = 0;
        uint64_t lane2Keeps = 0;
        uint64_t lane2Locks = 0;
        uint64_t lane2Parks = 0;
        std::string lastReason;
        std::string lastSampleResult = "none";
        bool locked = false;
    };

    AdaptiveTransportPolicy();

    void configure(TransportMode mode,
                   int64_t cacheCeilingBytes = kAdaptiveSharedCacheCeilingBytes,
                   int64_t lowWaterBytes = kAdaptiveLowWaterBytes);
    TransportMode mode() const { return mode_; }
    bool autoEnabled() const { return mode_ == TransportMode::Auto; }
    bool eligible() const { return eligible_; }
    bool locked() const { return locked_; }
    bool lane2Active() const { return state_ == State::Parallel; }
    State state() const { return state_; }
    int64_t cacheCeilingBytes() const { return cacheCeilingBytes_; }
    int64_t lowWaterBytes() const { return lowWaterBytes_; }

    // The strict identity guard is satisfied (or not) for this attempt. Once
    // false it stays false for the attempt; lock survives token rotation.
    void setEligible(bool eligible);

    // Qualification / epoch lifecycle. Every seek, renewal and restart starts
    // a new read epoch on one lane and requires fresh clean windows/samples.
    void resetReadEpoch();
    void noteCleanSequentialWindow();
    void noteUncleanWindow();
    void beginRenewal();
    void endRenewal();
    void onTokenRotation();

    void setContext(const Context& ctx) { ctx_ = ctx; }
    const Context& context() const { return ctx_; }

    // Accumulate one active read interval. Callers pass only intervals that
    // were active and comparable; paused/seeking/renewing/cache-full time is
    // never passed. Contiguous bytes are validated in-order bytes only.
    void observeActiveSlice(int64_t activeNs, uint64_t contiguousBytes,
                            int64_t firstHoleWaitNs, uint64_t rebuffers, int64_t nowNs);

    // Deterministic sample seam (same accounting as observeActiveSlice, with
    // an explicit sample boundary) used by policy tests and fixtures.
    void recordSample(bool dualLane, int64_t activeNs, uint64_t contiguousBytes,
                      int64_t firstHoleWaitNs, uint64_t rebuffers, int64_t nowNs,
                      bool comparable = true);

    bool shouldOpenLane2(int64_t nowNs) const;
    void onLane2Opened(int64_t nowNs);
    void onSampleInterrupted(int64_t nowNs);
    void onAuxiliaryFailure(bool throttled, int64_t retryAfterMs, int64_t nowNs);
    void onPressure(const std::string& reason, int64_t nowNs);
    bool backoffElapsed(int64_t nowNs) const;
    int64_t backoffUntilNs() const { return backoffUntilNs_; }

    Snapshot snapshot() const;

    // Pure helper exposed for tests/diagnostics: cache room for `windows`
    // additional reservations (both lanes if 2) inside the shared ceiling.
    bool cacheRoomFor(uint64_t usedBytes, int windows) const;

private:
    bool contextAllowsRead() const;
    bool measurementEligible() const;
    bool sameWindowShape(const Sample& a, const Sample& b) const;
    Sample meanSamples(const std::vector<Sample>& samples, size_t maxCount) const;
    void finishSingleSample(const Sample& sample, int64_t nowNs);
    void finishDualSample(const Sample& sample, bool comparable, int64_t nowNs);
    void parkLockedNoJudgment(const std::string& reason);
    void setBackoff(const std::string& reason, int64_t retryAfterMs, int64_t nowNs);
    void resetPartials();
    void resetRunwayTrend();

    TransportMode mode_ = TransportMode::Auto;
    bool eligible_ = false;
    bool locked_ = false;
    bool kept_ = false;
    State state_ = State::Disabled;
    int64_t cacheCeilingBytes_ = kAdaptiveSharedCacheCeilingBytes;
    int64_t lowWaterBytes_ = kAdaptiveLowWaterBytes;
    Context ctx_;

    uint64_t cleanWindows_ = 0;

    // Partial active slice being accumulated into the next 2-second sample.
    Sample partial_;
    uint64_t partialBytes_ = 0;
    bool partialDual_ = false;

    std::vector<Sample> singleSamples_;
    std::vector<Sample> dualSamples_;
    std::vector<Sample> baselineSamples_;
    Sample baselineMean_;

    uint64_t singleSamplesTotal_ = 0;
    uint64_t dualSamplesTotal_ = 0;
    uint64_t lane2Opens_ = 0;
    uint64_t lane2Keeps_ = 0;
    uint64_t lane2Locks_ = 0;
    uint64_t lane2Parks_ = 0;
    uint64_t backoffAttempts_ = 0;
    int64_t backoffUntilNs_ = 0;
    // Falling-runway trend over eligible active slices only. Reset by a new
    // read epoch, renewal/token rotation, or an ineligible interruption.
    bool hasLastRunway_ = false;
    bool runwayDropped_ = false;
    int64_t lastRunwayBytes_ = 0;
    int64_t runwayFallingNs_ = 0;

    // Observed active throughput across the attempt (safe measurement only).
    int64_t observedActiveNs_ = 0;
    uint64_t observedContiguousBytes_ = 0;

    std::string lastReason_;
    std::string lastSampleResult_ = "none";
};

} // namespace player
