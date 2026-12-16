#pragma once
#include <cstdint>
#include <memory>
#include <stop_token>
#include <string>

#include "media/media_source.hpp" // media::IdentityStrength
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
    bool open(const std::string& url, std::string& error,
              RangePolicy policy = RangePolicy::Standard,
              const GrantExpectations* grant = nullptr);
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
    };
    Stats stats() const;
private:
    std::unique_ptr<RangeImpl> impl_;
    AVIOContext* ctx_ = nullptr;
};
} // namespace player
