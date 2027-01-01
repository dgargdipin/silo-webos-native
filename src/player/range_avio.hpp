#pragma once
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <vector>

#include "media/direct_play_binding.hpp" // media::DirectPlayBinding
#include "media/media_source.hpp"        // media::IdentityStrength
#include "player/adaptive_transport.hpp" // TransportMode, AdaptiveTransportPolicy
struct AVIOContext;
namespace player {

struct RangeImpl;
// libcurl-backed AVIOContext for HTTP range reads (FFmpeg built
// --disable-network, so no FFmpeg http protocol). One easy handle is owned by
// the attempt and reused for every window (redirects included), so the
// connection cache survives between reads. The read window is 2 MiB and one
// successor window is prefetched on a worker thread while the caller consumes
// the current one: at most two windows (4 MiB) are resident per attempt.
// Seek outside the window resets it and refills via a new Range request. Strict:
// a 200 for a ranged request, a malformed or inconsistent Content-Range, a
// changed or disappearing ETag/Last-Modified/ total, an overflowing range or
// seek, or a truncated body fails with a classified error instead of corrupting
// the stream; every transfer stays bounded to the requested window. Transient
// refusals (408/425/429/5xx, connection or curl transfer errors, timeouts, a
// truncated body, and a 400 on a later window of an accepted representation)
// are retried within a bounded budget on the same easy handle and Range; only a
// terminal condition fails the read at once. Error strings never echo the URL
// (it may carry credentials/signatures) and server-supplied header values are
// capped to printable text.
// Three separate questions are answered here and never conflated:
//   LOCATOR CONTINUITY  did every window come from the same locator?  A
//     redirect may move the transfer within one locator (origin, path and
//     query, signatures aside), never to another locator: an ETag string from
//     one resource proves nothing about another, so nothing authorizes a path
//     change mid-stream.
//   REPRESENTATION VALIDATION  does a strong validator prove the same bytes?
//   DURABLE MEDIA IDENTITY  what may be stored and compared later?  Only a
//     verified identity; weak evidence gets its own accessor.
// Transport policy: only plain HTTP(S), and the locator's own scheme is a
// floor for the whole redirect chain — an https locator never continues over
// http, at any hop.
// Cancellation: setStopToken() aborts the probe and in-flight transfers
// promptly; reads then fail with AVERROR_EXIT and cancelled() stays true,
// so a caller can tell cancellation from EOF (AVERROR_EOF) and a fault.
// On-device DNS resolution through the webOS resolver is qualified
// separately; the host tests only cover loopback HTTP.
class RangeAvio {
public:
    // Standard keeps the legacy/manual-link identity rules (a weak or missing
    // validator with a known total stays "uncertain", never "verified"). Strict
    // is the Ether direct-play reader policy: every accepted window requires a
    // known total, a syntactically valid quoted strong ETag and identity
    // Content-Encoding, and every request after the validated initial window
    // carries If-Match for the pinned validator. A non-conforming origin fails
    // closed instead of being promoted to a verified direct-play identity.
    enum class RangePolicy { Standard, Strict };

    // Thread-safe playback-demand view shared by PlayerSession and RangeAvio.
    // Only typed activity/counters cross it; no URL/validator/token ever does.
    class PlaybackTransportControl {
    public:
        struct Activity {
            bool readDemandActive = false;
            bool paused = false;
            bool seeking = false;
            bool nearEof = false;
            bool cacheFull = false;
            double estimatedForwardDemandBytesPerSecond = 0.0;
            uint64_t externalRetainedBytes = 0;
            uint64_t rebufferCount = 0;
        };
        void setActivity(const Activity& activity) {
            std::lock_guard<std::mutex> lock(mutex_);
            activity_ = activity;
        }
        Activity activity() const {
            std::lock_guard<std::mutex> lock(mutex_);
            return activity_;
        }

    private:
        mutable std::mutex mutex_;
        Activity activity_;
    };

    // Adaptive transport configuration (Auto default; Single override). The
    // shared ceiling counts in-flight reservations, out-of-order and retained
    // RAM bytes together; there is no flash spill.
    struct TransportConfig {
        TransportMode mode = TransportMode::Auto;
        int64_t sharedCacheCeilingBytes = kAdaptiveSharedCacheCeilingBytes;
        int64_t lowWaterBytes = kAdaptiveLowWaterBytes;
        int lookaheadWindows = 4;
        double estimatedForwardDemandBytesPerSecond = 0.0;
        std::shared_ptr<PlaybackTransportControl> control;
        std::function<int64_t()> clockNs; // injectable monotonic clock (tests)
    };
    // Thread-safe bridge between the live RangeAvio prefetch loop, the
    // PlayerSession frame loop and the production grant-service callback path.
    // It carries only private in-memory renewal requests/candidates and safe
    // status; no URL/validator/handle ever leaves it into diagnostics.
    class DirectPlayTransportControl;

    // Expectations from a resolved Ether direct-play grant. When supplied,
    // Strict policy is mandatory and the very first real range response is
    // compared with every pinned expectation before any byte is published.
    struct GrantExpectations {
        std::string mediaUrl;       // expected authorized media URL
        std::string strongEtag;     // exact quoted strong entity-tag
        int64_t byteLength = 0;     // positive signed byte count
        std::string contentEncoding = "identity";
        std::string editionId;      // safe identity context for diagnostics
        std::string representationId;
        // Private live-renewal context (all in-memory capabilities).
        uint64_t attempt = 0;
        uint64_t grantGeneration = 1;
        std::string grantId;
        std::string renewalHandle;
        std::string selection = "explicit";
        std::string itemId;
        std::string expiresAt;
        std::string serverTime;
        int64_t remainingTtlNs = 0; // conservative lifetime measured at receipt
        int64_t deadlineSteadyNs = 0; // absolute conservative monotonic deadline
        int64_t renewalLeadNs = 5LL * 1000 * 1000 * 1000;
        std::shared_ptr<DirectPlayTransportControl> control;
        std::function<int64_t()> clockNs; // injectable monotonic clock (tests)
    };
    struct DirectPlayRenewalEvent {
        enum class Kind { Rotation, Failure };
        Kind kind = Kind::Rotation;
        uint64_t attempt = 0;
        uint64_t oldGrantGeneration = 0;
        GrantExpectations candidate; // Rotation only
        std::string reasonCode;      // Failure only (safe typed code)
        std::string detail;          // Failure only (redacted)
    };
    class DirectPlayTransportControl {
    public:
        DirectPlayTransportControl() = default;
        struct Status {
            bool valid = false;
            uint64_t attempt = 0;
            uint64_t grantGeneration = 0;
            uint64_t renewals = 0;
            bool renewalInFlight = false;
            std::string reasonCode;
            std::string detail;
        };
        void setRenewalRequest(std::function<void(uint64_t, uint64_t)> fn) {
            std::lock_guard<std::mutex> lock(mutex_);
            renewalRequest_ = std::move(fn);
        }
        void setClock(std::function<int64_t()> fn) {
            std::lock_guard<std::mutex> lock(mutex_);
            clockNs_ = std::move(fn);
        }
        int64_t nowNs() const {
            std::function<int64_t()> fn;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                fn = clockNs_;
            }
            if (fn) return fn();
            return 0;
        }
        bool hasClock() const {
            std::lock_guard<std::mutex> lock(mutex_);
            return static_cast<bool>(clockNs_);
        }
        bool requestRenewal(uint64_t attempt, uint64_t oldGeneration) {
            std::function<void(uint64_t, uint64_t)> fn;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                fn = renewalRequest_;
            }
            if (!fn) return false;
            fn(attempt, oldGeneration);
            return true;
        }
        bool submitGrantRotation(uint64_t attempt, uint64_t oldGeneration,
                                 const GrantExpectations& candidate) {
            DirectPlayRenewalEvent event;
            event.kind = DirectPlayRenewalEvent::Kind::Rotation;
            event.attempt = attempt;
            event.oldGrantGeneration = oldGeneration;
            event.candidate = candidate;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                events_.push_back(std::move(event));
            }
            cv_.notify_all();
            return true;
        }
        bool submitRenewalFailure(uint64_t attempt, uint64_t oldGeneration,
                                  std::string reasonCode, std::string detail = {}) {
            DirectPlayRenewalEvent event;
            event.kind = DirectPlayRenewalEvent::Kind::Failure;
            event.attempt = attempt;
            event.oldGrantGeneration = oldGeneration;
            event.reasonCode = std::move(reasonCode);
            event.detail = std::move(detail);
            {
                std::lock_guard<std::mutex> lock(mutex_);
                events_.push_back(std::move(event));
            }
            cv_.notify_all();
            return true;
        }
        bool takeEvent(DirectPlayRenewalEvent& out) {
            std::lock_guard<std::mutex> lock(mutex_);
            if (events_.empty()) return false;
            out = std::move(events_.front());
            events_.pop_front();
            return true;
        }
        void waitForEvent(int timeoutMs) {
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait_for(lock, std::chrono::milliseconds(timeoutMs),
                         [&] { return !events_.empty(); });
        }
        void beginRefillDeadline(int64_t nowNs) {
            std::lock_guard<std::mutex> lock(mutex_);
            if (refillActive_) return; // one episode deadline; never extend
            refillActive_ = true;
            refillStartedNs_ = nowNs;
            refillDeadlineNs_ = nowNs + 20LL * 1000 * 1000 * 1000;
        }
        void endRefillDeadline() {
            std::lock_guard<std::mutex> lock(mutex_);
            refillActive_ = false;
            refillStartedNs_ = 0;
            refillDeadlineNs_ = 0;
        }
        bool refillActive() const {
            std::lock_guard<std::mutex> lock(mutex_);
            return refillActive_;
        }
        int64_t refillStartedNs() const {
            std::lock_guard<std::mutex> lock(mutex_);
            return refillStartedNs_;
        }
        int64_t refillDeadlineNs() const {
            std::lock_guard<std::mutex> lock(mutex_);
            return refillDeadlineNs_;
        }
        void publishStatus(const Status& status) {
            std::lock_guard<std::mutex> lock(mutex_);
            status_ = status;
        }
        Status status() const {
            std::lock_guard<std::mutex> lock(mutex_);
            return status_;
        }
    private:
        mutable std::mutex mutex_;
        std::condition_variable cv_;
        std::function<void(uint64_t, uint64_t)> renewalRequest_;
        std::function<int64_t()> clockNs_;
        std::deque<DirectPlayRenewalEvent> events_;
        bool refillActive_ = false;
        int64_t refillStartedNs_ = 0;
        int64_t refillDeadlineNs_ = 0;
        Status status_;
    };

    RangeAvio();
    ~RangeAvio();
    RangeAvio(const RangeAvio&) = delete;
    RangeAvio& operator=(const RangeAvio&) = delete;
    // Applies to the probe and every later transfer, including one already
    // in flight. Call before open()/reads (assigning the token is not
    // synchronized); signal cancellation through the owning stop_source,
    // which is thread-safe. A token that is already requested keeps every
    // later transfer cancelled (a cancelled attempt cannot be resumed).
    void setStopToken(std::stop_token stop);
    // Optional non-terminal read interrupt (e.g. a replacement seek): wakes
    // readPacket() immediately without marking the attempt cancelled.
    void setReadInterrupt(std::function<bool()> pred);
    bool open(const std::string& url, std::string& error,
              RangePolicy policy = RangePolicy::Standard,
              const GrantExpectations* grant = nullptr);
    // Configures the adaptive two-lane transport for the next/current open.
    // Applies to Strict/grant attempts only; Standard/legacy links stay on one
    // lane even in Auto because they lack the pinned strict identity guard.
    void configureTransport(const TransportConfig& config);
    // True only after the first real 206 range validated against every grant
    // expectation. Never set in Standard/no-grant mode.
    bool grantVerified() const;
    // Typed named failure from the grant-bound reader (STRICT_GRANT_*), empty
    // when no grant violation occurred. Server header values/URLs never leak.
    std::string grantFailureReason() const;
    void close();
    void releaseContext(); // AVIOContext ownership transferred (FFmpeg owns/frees it)
    AVIOContext* context() { return ctx_; }
    int httpCode() const;
    const std::string& lastError() const;
    bool ranged() const; // true once a validated 206 window was served
    // DURABLE MEDIA IDENTITY: a digest of the locator (scheme+origin, path,
    // content-selecting query), the total length and the strong validator
    // observed on that locator. No URL part or header text reaches it, so it is
    // safe to publish. Empty unless identityStrength() == Verified: a weak
    // observation must never be stored or compared as a verified identity.
    std::string resourceIdentity() const;
    // What the evidence behind resourceIdentity()/uncertainIdentity() is worth.
    media::IdentityStrength identityStrength() const;
    // Weak durable identity: the same locator and total length with NO strong
    // validator, so different bytes of that length look identical. It may
    // support an explicitly uncertain resume offer ("continue where you left
    // off?") and must never be treated as verified or used to authorize
    // substitution. Empty unless identityStrength() == Uncertain.
    std::string uncertainIdentity() const;
    // Transport policy of a locator, public so the rule is provable without a
    // TLS origin: `secureLocator` is true for https, and a hop is allowed only
    // when it stays at least as protected as the locator (a plain-http locator
    // may upgrade, an https locator may never downgrade).
    static bool secureLocator(const std::string& url);
    static bool redirectHopAllowed(bool secureLocator, const std::string& nextUrl);
    bool cancelled() const;
    int64_t size() const;
    // Transport evidence of one attempt, reset by open(). `windows` counts the
    // validated 206 transfers; `prefetchedWindows` the ones already waiting in
    // the read-ahead slot when the caller needed them; `waitNs`/`copyNs` split
    // the caller's time between waiting for a transfer and copying buffered
    // bytes; `averageBytesPerSecond` is over the last kRollingWindows transfers
    // and stays 0 until one lands (check `windows`).
    struct Stats {
        uint64_t bytesRead = 0;         // media bytes handed to the caller
        uint64_t bytesTransferred = 0;  // body bytes of validated windows
        uint64_t windows = 0;           // completed validated 206 transfers
        uint64_t prefetchedWindows = 0; // already buffered when the caller asked
        uint64_t waitNs = 0;            // caller time waiting for a transfer
        uint64_t copyNs = 0;            // caller time copying buffered bytes
        double averageBytesPerSecond = 0;
        uint64_t rollingWindows = 0; // samples in the rolling average
        int64_t windowBytes = 0;     // configured read window (bytes)
        // Retry evidence: retries launched, transient failures observed, the
        // HTTP status of the last transient failure (0 = none), and the current
        // consecutive transient failure streak (reset by a validated window).
        uint64_t retries = 0;
        uint64_t transientFailures = 0;
        int lastTransientStatus = 0;
        int consecutiveFailures = 0;
        // Adaptive two-lane transport evidence (safe; no URL/validator/token).
        // Every attempt starts single-lane. `parallelReadLabel` is only ever
        // "Parallel read active" while lane 2 is actually active; no faster-x
        // or guaranteed-smooth claim is derived here.
        std::string transportMode = "auto";
        std::string lane2State = "single";
        bool parallelReadActive = false;
        std::string parallelReadLabel;
        double observedBytesPerSecond = 0;
        double singleLaneSampleBytesPerSecond = 0;
        double dualLaneSampleBytesPerSecond = 0;
        uint64_t singleLaneSamples = 0;
        uint64_t dualLaneSamples = 0;
        uint64_t cleanSequentialWindows = 0;
        uint64_t lane2Opens = 0;
        uint64_t lane2Keeps = 0;
        uint64_t lane2Locks = 0;
        uint64_t lane2Parks = 0;
        std::string lastLane2Reason;
        std::string lastSampleResult = "none";
        uint64_t cacheUsedBytes = 0;
        uint64_t cacheCeilingBytes = 0;
        uint64_t contiguousValidatedBytes = 0;
        int64_t runwayBytes = 0; // verified contiguous runway from current position
        uint64_t lane2Windows = 0;
        uint64_t lane2BytesTransferred = 0;
        int lastAuxiliaryStatus = 0;
        int64_t totalBytes = -1;
        // Live transport cursor & error diagnostics (safe; no URL/validator/token).
        int httpCode = 0;
        int64_t pos = 0;
        int64_t windowPos = 0;
        int64_t wantStart = -1;
        int64_t readyStart = -1;
        bool inFlight = false;
        bool ready = false;
        bool grantTerminal = false;
        bool transportTerminal = false;
        bool renewalInFlight = false;
        std::string lastError;
    };
    Stats stats() const;
    // Live grant renewal evidence (safe; no URL/validator/handle). Empty/0
    // before a grant-bound open with a renewal control.
    uint64_t grantGeneration() const;
    uint64_t grantRenewals() const;
    bool renewalInFlight() const;
    bool grantTerminalFailure() const;
    // Apply a rotated grant candidate on the prefetch thread: validates the
    // new URL with a real range probe at the current first missing byte before
    // rotating; old uncommitted bytes are discarded.
    bool submitGrantRotation(uint64_t attempt, uint64_t oldGeneration,
                             const GrantExpectations& candidate);
    bool submitRenewalFailure(uint64_t attempt, uint64_t oldGeneration,
                              std::string reasonCode, std::string detail = {});
private:
    std::unique_ptr<RangeImpl> impl_;
    AVIOContext* ctx_ = nullptr;
};


// Builds the private live-renewal expectations from a resolved direct-play
// binding. Used by PlayerSession's production open and by the renewal result
// callback path; never renders into diagnostics.
inline RangeAvio::GrantExpectations grantExpectationsFromBinding(
    const media::DirectPlayBinding& binding, uint64_t attempt,
    std::shared_ptr<RangeAvio::DirectPlayTransportControl> control = {}) {
    RangeAvio::GrantExpectations out;
    out.mediaUrl = binding.mediaUrl;
    out.strongEtag = binding.strongEtag;
    out.byteLength = binding.byteLength;
    out.contentEncoding = binding.contentEncoding;
    out.editionId = binding.editionId;
    out.representationId = binding.representationId;
    out.attempt = attempt;
    out.grantGeneration = binding.grantGeneration == 0 ? 1 : binding.grantGeneration;
    out.grantId = binding.grantId;
    out.renewalHandle = binding.renewalHandle;
    out.selection = binding.selection;
    out.itemId = binding.itemId;
    out.expiresAt = binding.expiresAt;
    out.serverTime = binding.serverTime;
    out.remainingTtlNs = binding.grantRemainingNs;
    out.deadlineSteadyNs = binding.grantDeadlineSteadyNs;
    out.control = std::move(control);
    return out;
}
} // namespace player
