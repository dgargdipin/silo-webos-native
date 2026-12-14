#pragma once
#include <cstdint>
#include <memory>
#include <stop_token>
#include <string>
struct AVIOContext;
namespace player {

// How much the observed evidence proves about the bytes behind an open
// resource. Only a strong validator proves a DURABLE MEDIA IDENTITY; a length
// observed on one locator is weak evidence, which may support an explicitly
// uncertain resume offer and nothing else.
enum class IdentityStrength {
    Unknown,   // nothing observed that could identify the bytes
    Uncertain, // locator and length only: the bytes could still differ
    Verified,  // a strong validator proved the bytes for this locator
};

struct RangeImpl;
// libcurl-backed AVIOContext for HTTP range reads (FFmpeg built
// --disable-network, so no FFmpeg http protocol). 256KB readahead
// window; seek outside the window resets it and refills via a new
// Range request. Strict: a 200 for a ranged request, a malformed or
// inconsistent Content-Range, a changed or disappearing ETag/Last-Modified/
// total, an overflowing range or seek, or a truncated body fails with a
// classified error instead of corrupting the stream; every transfer stays
// bounded to the requested window. Error strings never echo the URL (it may
// carry credentials/signatures) and server-supplied header values are capped
// to printable text.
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
    bool open(const std::string& url, std::string& error);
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
    IdentityStrength identityStrength() const;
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
private:
    std::unique_ptr<RangeImpl> impl_;
    AVIOContext* ctx_ = nullptr;
};
} // namespace player
