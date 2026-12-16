#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "ether/direct_play.hpp"
#include "media/direct_play_binding.hpp"

// Single-lane Ether direct-play renewal state machine (endtoend-ruling §3.3,
// implementation ruling §2/§4). The coordinator owns the attempt/seek/grant
// generations, fences every range completion, runs one single-flight renewal
// keyed by (attempt, oldGrantGeneration), probes the new URL at the current
// first missing byte before rotating, and never extends the one monotonic
// refill deadline.
//
// It performs no I/O. The caller asks the grant service for renewal using the
// decision's attempt/oldGrantGeneration, runs the new URL probe through the
// strict reader, and feeds both results back. All strings are safe typed
// reason codes; URLs, raw validators, renewal handles and bearer credentials
// never appear in decisions, recovery actions or diagnostics.
namespace ether {

inline constexpr int64_t kDirectPlayRefillDeadlineNs = 20LL * 1000 * 1000 * 1000;

struct DirectPlayRangeValidation {
    // True only when one real ranged response passed the strict expected
    // origin check (status 206, exact Content-Range, body length, pin).
    bool ok = false;
    int64_t requestedStart = 0;
    int64_t requestedEnd = 0;
    int64_t rangeStart = 0;
    int64_t rangeEnd = 0;
    int64_t totalLength = -1;
    std::string strongEtag; // in-memory comparison only; never published
    std::string contentEncoding;
    std::string effectiveUrl; // in-memory comparison only; never published
    // Named strict-reader refusal reason when !ok (e.g. STRICT_GRANT_HTTP_412).
    std::string reasonCode;
};

enum class DirectPlayRenewalAction {
    None,
    AcceptedRange,
    StaleIgnored,
    RequestRenewal,
    ProbeNewUrl,
    RotateAndRestart,
    StopFailure,
};

const char* directPlayRenewalActionName(DirectPlayRenewalAction action);

struct DirectPlayRenewalDecision {
    DirectPlayRenewalAction action = DirectPlayRenewalAction::None;
    uint64_t attempt = 0;
    uint64_t oldGrantGeneration = 0;
    uint64_t newGrantGeneration = 0;
    int64_t seekEpoch = 0;
    int64_t probeOffset = 0;
    int64_t probeEnd = 0;
    // True when beginRenewal hit an already-in-flight (attempt, oldGrant)
    // single-flight operation (no second transport request is needed).
    bool alreadyInFlight = false;
    // Stable uppercase failure code + redacted detail; empty on success.
    std::string reasonCode;
    std::string detail;
    std::vector<std::string> recoveryActions;

    bool stop() const { return action == DirectPlayRenewalAction::StopFailure; }
};

// Safe marker that begins one involuntary refill episode: one monotonic
// 20-second deadline from `nowNs`. Calling it again while the episode is live
// does not extend the deadline (H4).
class DirectPlayRefillDeadline {
public:
    void begin(int64_t nowNs) {
        if (active_) return; // never extend
        active_ = true;
        deadlineNs_ = nowNs + kDirectPlayRefillDeadlineNs;
    }
    void reset() {
        active_ = false;
        deadlineNs_ = 0;
    }
    bool active() const { return active_; }
    int64_t deadlineNs() const { return deadlineNs_; }
    bool expired(int64_t nowNs) const { return active_ && nowNs >= deadlineNs_; }
    int64_t remainingNs(int64_t nowNs) const {
        if (!active_) return 0;
        const int64_t rem = deadlineNs_ - nowNs;
        return rem > 0 ? rem : 0;
    }

private:
    bool active_ = false;
    int64_t deadlineNs_ = 0;
};

class DirectPlayRenewalCoordinator {
public:
    // Starts one attempt/lane at `firstMissingByte` (committed validated
    // bytes). The refill deadline begins now (20 s) and is never extended.
    void beginAttempt(uint64_t attempt, const media::DirectPlayBinding& grant,
                      int64_t firstMissingByte, int64_t nowNs);
    // Ends the attempt; later completions are fenced as stale.
    void endAttempt();

    uint64_t attempt() const { return attempt_; }
    bool active() const { return active_; }
    uint64_t grantGeneration() const { return activeGrant_.grantGeneration; }
    int64_t seekEpoch() const { return seekEpoch_; }
    int64_t firstMissingByte() const { return firstMissingByte_; }
    // Advance the committed contiguous boundary without changing the seek
    // epoch (out-of-order two-lane completions drain in order through the
    // reader). Never moves backwards or past the active grant length.
    void advanceFirstMissingByte(int64_t nextByte);
    // Number of currently admitted in-flight range requests (max two lanes).
    size_t activeRangeCount() const { return activeRequests_.size(); }
    bool renewalInFlight() const { return renewalActive_; }
    // Live refill episode control: the one 20-second deadline belongs to the
    // involuntary rebuffer episode, not to the attempt's whole lifetime.
    // beginRefillDeadline starts only when none is active (never extends).
    void beginRefillDeadline(int64_t nowNs) { deadline_.begin(nowNs); }
    void endRefillDeadline() { deadline_.reset(); }
    bool refillDeadlineActive() const { return deadline_.active(); }
    int64_t renewalOldGeneration() const { return renewalOldGeneration_; }
    int64_t refillDeadlineNs() const { return deadline_.deadlineNs(); }
    uint64_t renewalsCompleted() const { return renewalsCompleted_; }
    uint64_t laneRestarts() const { return laneRestarts_; }
    bool stopped() const { return stopped_; }
    const std::string& lastFailureReason() const { return lastFailureReason_; }
    // Safe projection of the active binding: no media URL, raw validator or
    // renewal handle.
    std::string safeSummary() const;
    // The candidate grant awaiting a probe validation. In-memory only; its
    // private transport fields are for the probe/reader, never diagnostics.
    const media::DirectPlayBinding* pendingCandidate() const {
        return renewalCandidate_ ? &*renewalCandidate_ : nullptr;
    }

    // Dispatch a ranged request under the current (attempt, seekEpoch,
    // grantGeneration). Returns false when the lane is not admitting.
    bool beginRangeRequest(int64_t requestedStart, int64_t requestedEnd);
    // Fence + validate one range completion by (attempt, seekEpoch,
    // grantGeneration, requestedRange). Old generation completions after
    // renewal started are stale (only validated committed bytes survive).
    DirectPlayRenewalDecision onRangeComplete(uint64_t attempt, int64_t seekEpoch,
                                              uint64_t grantGeneration,
                                              int64_t requestedStart, int64_t requestedEnd,
                                              const DirectPlayRangeValidation& validation,
                                              int64_t nowNs);
    // Single-flight renewal: first call requests it; a repeated call for the
    // same active (attempt, oldGrantGeneration) reports alreadyInFlight.
    DirectPlayRenewalDecision beginRenewal(uint64_t attempt, int64_t nowNs);
    // A seek during renewal does not cancel the renewal. It changes the seek
    // epoch/first missing byte; if a candidate grant is already present it
    // requests a fresh probe at the new offset.
    DirectPlayRenewalDecision onSeek(int64_t newFirstMissingByte, int64_t nowNs);
    // Renewal response from the grant service. New grant must preserve the
    // complete binding and rotate grant id/handle/URL; then the caller probes
    // the new URL at the current first missing byte (action ProbeNewUrl).
    DirectPlayRenewalDecision onRenewalResponse(uint64_t attempt, uint64_t oldGrantGeneration,
                                                const DirectPlayGrant* newGrant,
                                                const std::string& failureReasonCode,
                                                const std::string& failureDetail, int64_t nowNs);
    // Validate the new URL probe at `offset` under `seekEpochAtProbe`.
    DirectPlayRenewalDecision onProbeResult(uint64_t attempt, uint64_t oldGrantGeneration,
                                            int64_t seekEpochAtProbe, int64_t offset,
                                            const DirectPlayRangeValidation& validation,
                                            int64_t nowNs);
    // Check the one monotonic refill deadline (renewal never extends it).
    DirectPlayRenewalDecision onDeadlineCheck(int64_t nowNs);

private:
    DirectPlayRenewalDecision decision(DirectPlayRenewalAction action,
                                       uint64_t oldGeneration = 0) const;
    DirectPlayRenewalDecision stopFailure(const std::string& reasonCode,
                                          const std::string& detail = {},
                                          uint64_t oldGeneration = 0);
    DirectPlayRenewalDecision deadlineDecision(int64_t nowNs);
    DirectPlayRenewalDecision validateProbeAt(int64_t nowNs, int64_t seekEpochAtProbe,
                                              int64_t offset,
                                              const DirectPlayRangeValidation& validation);
    bool rangeAdmissible(int64_t start, int64_t end) const;
    static std::string validationReason(const DirectPlayRangeValidation& validation);

    // Two lanes share one attempt/seekEpoch/grantGeneration and are fenced by
    // their own requested range. The renewal owner clears all of them at once
    // and rejects old-generation completions.
    struct ActiveRange {
        int64_t start = 0;
        int64_t end = 0;
        int64_t seekEpoch = 0;
        uint64_t generation = 0;
    };

    bool active_ = false;
    bool stopped_ = false;
    uint64_t attempt_ = 0;
    media::DirectPlayBinding activeGrant_;
    int64_t firstMissingByte_ = 0;
    int64_t seekEpoch_ = 0;
    DirectPlayRefillDeadline deadline_;
    std::vector<ActiveRange> activeRequests_;

    bool renewalActive_ = false;
    uint64_t renewalOldGeneration_ = 0;
    std::optional<media::DirectPlayBinding> renewalCandidate_;
    uint64_t renewalCandidateGeneration_ = 0;
    int64_t renewalCandidateSeekEpoch_ = 0;
    int64_t renewalCandidateOffset_ = 0;
    bool probeDispatched_ = false;

    uint64_t renewalsCompleted_ = 0;
    uint64_t laneRestarts_ = 0;
    std::string lastFailureReason_;
};

} // namespace ether
