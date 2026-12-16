#include "player/adaptive_transport.hpp"

#include <algorithm>
#include <cmath>

namespace player {

const char* transportModeName(TransportMode mode) {
    return mode == TransportMode::Single ? "single" : "auto";
}

AdaptiveTransportPolicy::AdaptiveTransportPolicy() { configure(TransportMode::Auto); }

void AdaptiveTransportPolicy::configure(TransportMode mode, int64_t cacheCeilingBytes,
                                        int64_t lowWaterBytes) {
    mode_ = mode;
    cacheCeilingBytes_ = cacheCeilingBytes > 0 ? cacheCeilingBytes
                                               : kAdaptiveSharedCacheCeilingBytes;
    lowWaterBytes_ = lowWaterBytes >= 0 ? lowWaterBytes : kAdaptiveLowWaterBytes;
    eligible_ = false;
    locked_ = false;
    kept_ = false;
    state_ = mode_ == TransportMode::Single ? State::Disabled : State::Disabled;
    ctx_ = Context{};
    ctx_.lowWaterBytes = lowWaterBytes_;
    cleanWindows_ = 0;
    resetPartials();
    singleSamples_.clear();
    dualSamples_.clear();
    baselineSamples_.clear();
    baselineMean_ = Sample{};
    singleSamplesTotal_ = 0;
    dualSamplesTotal_ = 0;
    lane2Opens_ = 0;
    lane2Keeps_ = 0;
    lane2Locks_ = 0;
    lane2Parks_ = 0;
    backoffAttempts_ = 0;
    backoffUntilNs_ = 0;
    observedActiveNs_ = 0;
    observedContiguousBytes_ = 0;
    hasLastRunway_ = false;
    runwayDropped_ = false;
    lastRunwayBytes_ = 0;
    runwayFallingNs_ = 0;
    lastReason_.clear();
    lastSampleResult_ = "none";
}

bool AdaptiveTransportPolicy::contextAllowsRead() const {
    return ctx_.readDemandActive && !ctx_.paused && !ctx_.seeking && !ctx_.nearEof &&
           !ctx_.renewing && !ctx_.cacheFull;
}

bool AdaptiveTransportPolicy::measurementEligible() const {
    return contextAllowsRead() && ctx_.singleWidthSchedulable && ctx_.dualWidthHeadroom;
}

bool AdaptiveTransportPolicy::sameWindowShape(const Sample& a, const Sample& b) const {
    return a.lookaheadDepthWindows == b.lookaheadDepthWindows &&
           a.windowBytes == b.windowBytes && a.windowBytes > 0 &&
           a.lookaheadDepthWindows > 0;
}

void AdaptiveTransportPolicy::resetRunwayTrend() {
    hasLastRunway_ = false;
    runwayDropped_ = false;
    lastRunwayBytes_ = 0;
    runwayFallingNs_ = 0;
}

bool AdaptiveTransportPolicy::cacheRoomFor(uint64_t usedBytes, int windows) const {
    if (windows < 0) return false;
    const uint64_t windowWindow = ctx_.windowBytes > 0
                                      ? ctx_.windowBytes
                                      : static_cast<uint64_t>(kAdaptiveWindowBytes);
    const uint64_t add = windowWindow * static_cast<uint64_t>(windows);
    if (usedBytes > static_cast<uint64_t>(cacheCeilingBytes_)) return false;
    return static_cast<uint64_t>(cacheCeilingBytes_) - usedBytes >= add;
}

void AdaptiveTransportPolicy::setEligible(bool eligible) {
    if (!eligible) {
        eligible_ = false;
        if (!locked_) state_ = State::Disabled;
        resetPartials();
        resetRunwayTrend();
        return;
    }
    if (mode_ != TransportMode::Auto) return;
    eligible_ = true;
    if (state_ == State::Disabled && !locked_) state_ = State::Parked;
}

void AdaptiveTransportPolicy::parkLockedNoJudgment(const std::string& reason) {
    if (state_ == State::Parallel) {
        state_ = State::Parked;
        ++lane2Parks_;
        lastSampleResult_ = "incomparable";
        lastReason_ = reason.empty() ? std::string("incomparable_sample") : reason;
    }
    resetPartials();
    dualSamples_.clear();
    kept_ = false;
}

void AdaptiveTransportPolicy::resetReadEpoch() {
    cleanWindows_ = 0;
    singleSamples_.clear();
    baselineSamples_.clear();
    baselineMean_ = Sample{};
    if (mode_ == TransportMode::Auto && eligible_ && !locked_) {
        if (state_ == State::Parallel) ++lane2Parks_;
        state_ = State::Parked;
    }
    resetPartials();
    resetRunwayTrend();
    dualSamples_.clear();
    kept_ = false;
    backoffUntilNs_ = 0;
    backoffAttempts_ = 0;
    lastReason_ = "read_epoch";
}

void AdaptiveTransportPolicy::noteCleanSequentialWindow() {
    if (mode_ != TransportMode::Auto || !eligible_ || locked_) return;
    if (state_ == State::Disabled) return;
    if (cleanWindows_ < 1000000) ++cleanWindows_;
}

void AdaptiveTransportPolicy::noteUncleanWindow() {
    cleanWindows_ = 0;
}

void AdaptiveTransportPolicy::beginRenewal() {
    if (state_ == State::Parallel) {
        ++lane2Parks_;
        lastReason_ = "renewal";
        lastSampleResult_ = "incomparable";
    }
    if (mode_ == TransportMode::Auto && eligible_ && !locked_) state_ = State::Parked;
    cleanWindows_ = 0;
    singleSamples_.clear();
    baselineSamples_.clear();
    baselineMean_ = Sample{};
    dualSamples_.clear();
    resetPartials();
    resetRunwayTrend();
    kept_ = false;
    backoffUntilNs_ = 0;
    backoffAttempts_ = 0;
}

void AdaptiveTransportPolicy::endRenewal() {
    if (mode_ == TransportMode::Auto && eligible_ && !locked_) {
        state_ = State::Parked;
    }
}

void AdaptiveTransportPolicy::onTokenRotation() {
    // v1: a comparable sample failure locks the attempt to one lane; rotating
    // the token/generation never reopens it.
    if (locked_) {
        state_ = State::Locked;
        return;
    }
    if (mode_ == TransportMode::Auto && eligible_) state_ = State::Parked;
    cleanWindows_ = 0;
    singleSamples_.clear();
    baselineSamples_.clear();
    baselineMean_ = Sample{};
    dualSamples_.clear();
    resetPartials();
    resetRunwayTrend();
}

void AdaptiveTransportPolicy::resetPartials() {
    partial_ = Sample{};
    partialBytes_ = 0;
    partialDual_ = false;
}

AdaptiveTransportPolicy::Sample AdaptiveTransportPolicy::meanSamples(
    const std::vector<Sample>& samples, size_t maxCount) const {
    Sample out;
    if (samples.empty() || maxCount == 0) return out;
    const size_t begin = samples.size() > maxCount ? samples.size() - maxCount : 0;
    size_t count = 0;
    for (size_t i = begin; i < samples.size(); ++i) {
        out.goodputBytesPerSecond += samples[i].goodputBytesPerSecond;
        out.firstHoleWaitNs += samples[i].firstHoleWaitNs;
        out.rebuffers += samples[i].rebuffers;
        out.activeNs += samples[i].activeNs;
        ++count;
    }
    if (count == 0) return Sample{};
    out.goodputBytesPerSecond /= static_cast<double>(count);
    out.firstHoleWaitNs /= static_cast<int64_t>(count);
    out.rebuffers /= count;
    out.activeNs /= static_cast<int64_t>(count);
    out.lookaheadDepthWindows = samples.back().lookaheadDepthWindows;
    out.windowBytes = samples.back().windowBytes;
    return out;
}

void AdaptiveTransportPolicy::finishSingleSample(const Sample& sample, int64_t /*nowNs*/) {
    singleSamples_.push_back(sample);
    if (singleSamples_.size() > 16) singleSamples_.erase(singleSamples_.begin());
    ++singleSamplesTotal_;
}

void AdaptiveTransportPolicy::finishDualSample(const Sample& sample, bool comparable,
                                               int64_t nowNs) {
    if (!comparable) {
        parkLockedNoJudgment("incomparable_sample");
        return;
    }
    if (state_ != State::Parallel) return;
    if (!baselineMean_.windowBytes || !sameWindowShape(sample, baselineMean_)) {
        parkLockedNoJudgment("window_shape_mismatch");
        return;
    }
    if (kept_) {
        dualSamples_.clear();
        dualSamples_.push_back(sample);
        ++dualSamplesTotal_;
        return;
    }
    // Every sample in the comparison must cover the same matched depth/target
    // shape; otherwise dual is parked without recording a win or loss.
    for (const Sample& prior : dualSamples_) {
        if (!sameWindowShape(prior, baselineMean_)) {
            parkLockedNoJudgment("window_shape_mismatch");
            return;
        }
    }
    dualSamples_.push_back(sample);
    ++dualSamplesTotal_;
    if (dualSamples_.size() < static_cast<size_t>(kAdaptiveDualLaneSamplesRequired)) return;

    const Sample dual = meanSamples(dualSamples_,
                                    static_cast<size_t>(kAdaptiveDualLaneSamplesRequired));
    const Sample& single = baselineMean_;
    const bool goodputOk =
        single.goodputBytesPerSecond > 0.0 &&
        dual.goodputBytesPerSecond >=
            single.goodputBytesPerSecond * kAdaptiveKeepImprovementFactor;
    const bool waitOk = dual.firstHoleWaitNs <= single.firstHoleWaitNs;
    const bool rebufferOk = dual.rebuffers <= single.rebuffers;
    if (goodputOk && waitOk && rebufferOk) {
        kept_ = true;
        ++lane2Keeps_;
        lastSampleResult_ = "kept";
        lastReason_ = "gain_verified";
        // Keep sampling for diagnostics, but do not run the keep/lock decision
        // again unless lane 2 is parked and re-opened later.
        dualSamples_.clear();
        dualSamples_.push_back(sample); // retain latest measured sample
        return;
    }

    // Comparable failure: lock this attempt to one lane. Seek, renewal and a
    // token rotation never reopen the attempt in v1.
    locked_ = true;
    ++lane2Locks_;
    state_ = State::Locked;
    lastSampleResult_ = "locked";
    if (!goodputOk) lastReason_ = "insufficient_gain";
    else if (!waitOk) lastReason_ = "worse_first_hole_wait";
    else lastReason_ = "added_rebuffer";
    dualSamples_.clear();
    resetPartials();
    kept_ = false;
    (void)nowNs;
}

void AdaptiveTransportPolicy::observeActiveSlice(int64_t activeNs, uint64_t contiguousBytes,
                                                 int64_t firstHoleWaitNs,
                                                 uint64_t rebuffers, int64_t nowNs) {
    if (activeNs <= 0) return;
    if (activeNs > 60LL * 1000 * 1000 * 1000) activeNs = 60LL * 1000 * 1000 * 1000;
    if (mode_ != TransportMode::Auto || !eligible_) return;
    if (!measurementEligible()) {
        // Idle/paused/cache-full wall time is not a throughput measurement and
        // must not let a partial slice bridge across the interruption.
        if (state_ == State::Parallel) onSampleInterrupted(nowNs);
        else {
            resetPartials();
            resetRunwayTrend();
        }
        return;
    }
    if (firstHoleWaitNs < 0) firstHoleWaitNs = 0;
    observedActiveNs_ += activeNs;
    observedContiguousBytes_ += contiguousBytes;

    // Track a runway only while there is real schedulable work and headroom at
    // both widths. A stable low value after a reset is not "falling"; require
    // an observed decrease and enough eligible time below low water.
    const int64_t lowWater =
        ctx_.lowWaterBytes > 0 ? ctx_.lowWaterBytes : lowWaterBytes_;
    if (ctx_.runwayBytes >= 0) {
        if (hasLastRunway_ && ctx_.runwayBytes < lastRunwayBytes_) {
            runwayDropped_ = true;
            runwayFallingNs_ += activeNs;
        } else if (hasLastRunway_ && ctx_.runwayBytes > lastRunwayBytes_) {
            runwayDropped_ = false;
            runwayFallingNs_ = 0;
        } else if (hasLastRunway_ && runwayDropped_ && ctx_.runwayBytes <= lowWater) {
            // A genuine drop that stays at/below low water remains a falling
            // runway condition rather than being erased by a refill tick.
            runwayFallingNs_ += activeNs;
        }
        hasLastRunway_ = true;
        lastRunwayBytes_ = ctx_.runwayBytes;
    }
    (void)lowWater;

    if (state_ == State::Parallel) {
        if (!contextAllowsRead()) {
            onSampleInterrupted(nowNs);
            return;
        }
        if (!partialDual_ && partial_.activeNs > 0) {
            // A single-lane partial cannot be mixed into a dual-lane sample.
            resetPartials();
        }
        // A sample cannot mix different lookahead depths or target window
        // sizes: matched windows require an identical shape.
        const int depth = ctx_.lookaheadDepthWindows;
        const uint64_t win = ctx_.windowBytes;
        if ((partial_.activeNs > 0 &&
             (partial_.lookaheadDepthWindows != depth || partial_.windowBytes != win)) ||
            depth <= 0 || win == 0) {
            parkLockedNoJudgment("window_shape_mismatch");
            return;
        }
        partialDual_ = true;
        if (partial_.activeNs == 0) {
            partial_.lookaheadDepthWindows = depth;
            partial_.windowBytes = win;
        }
        partial_.activeNs += activeNs;
        partial_.rebuffers += rebuffers;
        partial_.firstHoleWaitNs += firstHoleWaitNs;
        // Caller passes contiguous validated bytes only; out-of-order bytes
        // never enter this counter.
        partialBytes_ += contiguousBytes;
        const double seconds = static_cast<double>(partial_.activeNs) / 1e9;
        partial_.goodputBytesPerSecond =
            seconds > 0.0 ? static_cast<double>(partialBytes_) / seconds : 0.0;
        if (partial_.activeNs >= kAdaptiveSampleDurationNs) {
            const Sample done = partial_;
            resetPartials();
            if (!contextAllowsRead() || !measurementEligible()) {
                parkLockedNoJudgment("incomparable_sample");
                return;
            }
            finishDualSample(done, true, nowNs);
        }
        return;
    }

    if (state_ == State::Parked || state_ == State::Backoff) {
        if (!contextAllowsRead()) {
            resetPartials();
            return;
        }
        if (partialDual_) resetPartials();
        const int depth = ctx_.lookaheadDepthWindows;
        const uint64_t win = ctx_.windowBytes;
        if ((partial_.activeNs > 0 &&
             (partial_.lookaheadDepthWindows != depth || partial_.windowBytes != win)) ||
            depth <= 0 || win == 0) {
            resetPartials();
            return;
        }
        partialDual_ = false;
        if (partial_.activeNs == 0) {
            partial_.lookaheadDepthWindows = depth;
            partial_.windowBytes = win;
        }
        partial_.activeNs += activeNs;
        partial_.rebuffers += rebuffers;
        partial_.firstHoleWaitNs += firstHoleWaitNs;
        partialBytes_ += contiguousBytes;
        const double seconds = static_cast<double>(partial_.activeNs) / 1e9;
        partial_.goodputBytesPerSecond =
            seconds > 0.0 ? static_cast<double>(partialBytes_) / seconds : 0.0;
        if (partial_.activeNs >= kAdaptiveSampleDurationNs) {
            const Sample done = partial_;
            resetPartials();
            if (!contextAllowsRead() || !measurementEligible()) return;
            finishSingleSample(done, nowNs);
        }
    }
}

void AdaptiveTransportPolicy::recordSample(bool dualLane, int64_t activeNs,
                                           uint64_t contiguousBytes,
                                           int64_t firstHoleWaitNs, uint64_t rebuffers,
                                           int64_t nowNs, bool comparable) {
    if (activeNs < kAdaptiveSampleDurationNs) return;
    if (mode_ != TransportMode::Auto || !eligible_ || !measurementEligible()) return;
    Sample s;
    s.activeNs = activeNs;
    s.goodputBytesPerSecond =
        activeNs > 0 ? static_cast<double>(contiguousBytes) * 1e9 /
                           static_cast<double>(activeNs)
                     : 0.0;
    s.firstHoleWaitNs = firstHoleWaitNs < 0 ? 0 : firstHoleWaitNs;
    s.rebuffers = rebuffers;
    s.lookaheadDepthWindows = ctx_.lookaheadDepthWindows;
    s.windowBytes = ctx_.windowBytes;
    if (!dualLane) {
        if (locked_) return;
        if (state_ == State::Parallel) return;
        finishSingleSample(s, nowNs);
        return;
    }
    if (state_ != State::Parallel) return;
    finishDualSample(s, comparable && contextAllowsRead() && measurementEligible(), nowNs);
}

bool AdaptiveTransportPolicy::shouldOpenLane2(int64_t nowNs) const {
    if (mode_ != TransportMode::Auto || !eligible_ || locked_) return false;
    if (state_ == State::Backoff) {
        if (nowNs < backoffUntilNs_) return false;
    } else if (state_ != State::Parked) {
        return false;
    }
    if (state_ == State::Locked || state_ == State::Disabled) return false;
    if (cleanWindows_ < static_cast<uint64_t>(kAdaptiveCleanSequentialWindows)) return false;
    if (singleSamples_.size() <
        static_cast<size_t>(kAdaptiveSingleLaneSamplesRequired))
        return false;
    if (!measurementEligible()) return false;
    if (!cacheRoomFor(ctx_.cacheUsedBytes, 2)) return false;

    const size_t needed = static_cast<size_t>(kAdaptiveSingleLaneSamplesRequired);
    const double demand = ctx_.estimatedForwardDemandBytesPerSecond;
    // Sustained deficit: every one of the recent eligible samples is below
    // the headroom threshold rather than letting one slow slice trigger on a
    // mean. Samples must share the matched window shape.
    bool sustainedGoodput = demand > 0.0;
    const Sample currentShapeSample = singleSamples_.back();
    for (size_t i = singleSamples_.size() - needed; i < singleSamples_.size(); ++i) {
        if (!sameWindowShape(singleSamples_[i], currentShapeSample) ||
            singleSamples_[i].goodputBytesPerSecond >=
                kAdaptiveDemandHeadroomFactor * demand) {
            sustainedGoodput = false;
            break;
        }
    }
    const int64_t lowWater =
        ctx_.lowWaterBytes > 0 ? ctx_.lowWaterBytes : lowWaterBytes_;
    // Genuinely falling runway: an observed decrease during eligible active
    // time that reached/remained at low water for at least one sample window.
    const bool runwayFalling =
        lowWater > 0 && ctx_.runwayBytes <= lowWater && hasLastRunway_ &&
        lastRunwayBytes_ <= lowWater && runwayFallingNs_ >= kAdaptiveSampleDurationNs;
    return sustainedGoodput || runwayFalling;
}

void AdaptiveTransportPolicy::onLane2Opened(int64_t /*nowNs*/) {
    if (mode_ != TransportMode::Auto || !eligible_ || locked_) return;
    if (state_ != State::Parked && state_ != State::Backoff) return;
    state_ = State::Parallel;
    ++lane2Opens_;
    baselineSamples_ = singleSamples_;
    baselineMean_ =
        meanSamples(baselineSamples_, static_cast<size_t>(kAdaptiveSingleLaneSamplesRequired));
    dualSamples_.clear();
    resetPartials();
    kept_ = false;
    lastSampleResult_ = "pending";
    lastReason_.clear();
}

void AdaptiveTransportPolicy::onSampleInterrupted(int64_t /*nowNs*/) {
    resetRunwayTrend();
    if (state_ == State::Parallel) {
        parkLockedNoJudgment("incomparable_sample");
    } else {
        resetPartials();
        dualSamples_.clear();
    }
}

void AdaptiveTransportPolicy::setBackoff(const std::string& reason, int64_t retryAfterMs,
                                         int64_t nowNs) {
    if (mode_ != TransportMode::Auto || !eligible_ || locked_) return;
    if (state_ == State::Parallel) ++lane2Parks_;
    state_ = State::Backoff;
    ++backoffAttempts_;
    const int shift = static_cast<int>(std::min<uint64_t>(backoffAttempts_ - 1, 4));
    int64_t delayMs = kAdaptiveBackoffBaseMs << shift;
    if (delayMs > kAdaptiveBackoffCapMs) delayMs = kAdaptiveBackoffCapMs;
    if (retryAfterMs > delayMs) delayMs = retryAfterMs;
    if (delayMs < 0) delayMs = 0;
    if (delayMs > 60LL * 1000) delayMs = 60LL * 1000; // bounded wait, deadline untouched
    backoffUntilNs_ = nowNs + delayMs * 1000000LL;
    lastReason_ = reason;
    lastSampleResult_ = "parked";
    dualSamples_.clear();
    resetPartials();
    kept_ = false;
}

void AdaptiveTransportPolicy::onAuxiliaryFailure(bool throttled, int64_t retryAfterMs,
                                                 int64_t nowNs) {
    setBackoff(throttled ? "throttled" : "auxiliary_error", retryAfterMs, nowNs);
}

void AdaptiveTransportPolicy::onPressure(const std::string& reason, int64_t nowNs) {
    setBackoff(reason.empty() ? std::string("pressure") : reason, 0, nowNs);
}

bool AdaptiveTransportPolicy::backoffElapsed(int64_t nowNs) const {
    return state_ == State::Backoff && nowNs >= backoffUntilNs_;
}

AdaptiveTransportPolicy::Snapshot AdaptiveTransportPolicy::snapshot() const {
    Snapshot out;
    out.mode = mode_;
    out.eligible = eligible_;
    out.state = state_;
    out.locked = locked_;
    switch (state_) {
        case State::Disabled: out.laneState = "single"; break;
        case State::Parked: out.laneState = "parked"; break;
        case State::Parallel: out.laneState = "parallel"; break;
        case State::Backoff: out.laneState = "backoff"; break;
        case State::Locked: out.laneState = "locked"; break;
    }
    out.parallelReadActive = state_ == State::Parallel;
    out.parallelReadLabel = out.parallelReadActive ? "Parallel read active" : "";
    if (observedActiveNs_ > 0) {
        out.observedBytesPerSecond =
            static_cast<double>(observedContiguousBytes_) * 1e9 /
            static_cast<double>(observedActiveNs_);
    }
    const Sample single =
        meanSamples(singleSamples_, static_cast<size_t>(kAdaptiveSingleLaneSamplesRequired));
    out.singleLaneSampleBytesPerSecond =
        singleSamples_.empty() ? 0.0 : single.goodputBytesPerSecond;
    if (!dualSamples_.empty()) {
        const Sample dual =
            meanSamples(dualSamples_, static_cast<size_t>(kAdaptiveDualLaneSamplesRequired));
        out.dualLaneSampleBytesPerSecond = dual.goodputBytesPerSecond;
    }
    out.singleLaneSamples = singleSamplesTotal_;
    out.dualLaneSamples = dualSamplesTotal_;
    out.cleanSequentialWindows = cleanWindows_;
    out.lane2Opens = lane2Opens_;
    out.lane2Keeps = lane2Keeps_;
    out.lane2Locks = lane2Locks_;
    out.lane2Parks = lane2Parks_;
    out.lastReason = lastReason_;
    out.lastSampleResult = lastSampleResult_;
    return out;
}

} // namespace player
