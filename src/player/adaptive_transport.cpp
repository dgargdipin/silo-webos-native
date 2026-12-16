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
    lastReason_.clear();
    lastSampleResult_ = "none";
}

bool AdaptiveTransportPolicy::contextAllowsRead() const {
    return ctx_.readDemandActive && !ctx_.paused && !ctx_.seeking && !ctx_.nearEof &&
           !ctx_.renewing && !ctx_.cacheFull;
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
    if (kept_) {
        dualSamples_.clear();
        dualSamples_.push_back(sample);
        ++dualSamplesTotal_;
        return;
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
    if (mode_ != TransportMode::Auto || !eligible_) {
        // Still record observed active throughput for diagnostics.
        observedActiveNs_ += activeNs;
        observedContiguousBytes_ += contiguousBytes;
        return;
    }
    if (firstHoleWaitNs < 0) firstHoleWaitNs = 0;
    observedActiveNs_ += activeNs;
    observedContiguousBytes_ += contiguousBytes;

    if (state_ == State::Parallel) {
        if (!contextAllowsRead()) {
            onSampleInterrupted(nowNs);
            return;
        }
        if (!partialDual_ && partial_.activeNs > 0) {
            // A single-lane partial cannot be mixed into a dual-lane sample.
            resetPartials();
        }
        partialDual_ = true;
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
            if (!contextAllowsRead()) {
                parkLockedNoJudgment("incomparable_sample");
                return;
            }
            finishDualSample(done, true, nowNs);
        }
        return;
    }

    if (state_ == State::Parked) {
        if (!contextAllowsRead()) {
            resetPartials();
            return;
        }
        if (partialDual_) resetPartials();
        partialDual_ = false;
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
            if (!contextAllowsRead()) return;
            finishSingleSample(done, nowNs);
        }
    }
}

void AdaptiveTransportPolicy::recordSample(bool dualLane, int64_t activeNs,
                                           uint64_t contiguousBytes,
                                           int64_t firstHoleWaitNs, uint64_t rebuffers,
                                           int64_t nowNs, bool comparable) {
    if (activeNs < kAdaptiveSampleDurationNs) return;
    Sample s;
    s.activeNs = activeNs;
    s.goodputBytesPerSecond =
        activeNs > 0 ? static_cast<double>(contiguousBytes) * 1e9 /
                           static_cast<double>(activeNs)
                     : 0.0;
    s.firstHoleWaitNs = firstHoleWaitNs < 0 ? 0 : firstHoleWaitNs;
    s.rebuffers = rebuffers;
    if (!dualLane) {
        if (mode_ != TransportMode::Auto || !eligible_ || locked_) return;
        if (state_ == State::Parallel) return;
        if (!contextAllowsRead()) return;
        finishSingleSample(s, nowNs);
        return;
    }
    if (state_ != State::Parallel) return;
    finishDualSample(s, comparable && contextAllowsRead(), nowNs);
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
    if (!contextAllowsRead()) return false;
    if (!cacheRoomFor(ctx_.cacheUsedBytes, 2)) return false;

    const Sample single =
        meanSamples(singleSamples_, static_cast<size_t>(kAdaptiveSingleLaneSamplesRequired));
    const bool sustainedGoodput =
        ctx_.estimatedForwardDemandBytesPerSecond > 0.0 &&
        single.goodputBytesPerSecond <
            kAdaptiveDemandHeadroomFactor * ctx_.estimatedForwardDemandBytesPerSecond;
    const int64_t lowWater =
        ctx_.lowWaterBytes > 0 ? ctx_.lowWaterBytes : lowWaterBytes_;
    const bool runwayLow = lowWater > 0 && ctx_.runwayBytes <= lowWater;
    return sustainedGoodput || runwayLow;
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
