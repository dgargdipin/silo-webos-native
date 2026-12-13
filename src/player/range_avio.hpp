#pragma once
#include <cstdint>
#include <memory>
#include <stop_token>
#include <string>
struct AVIOContext;
namespace player {
struct RangeImpl;
// libcurl-backed AVIOContext for HTTP range reads (FFmpeg built
// --disable-network, so no FFmpeg http protocol). 256KB readahead
// window; seek outside the window resets it and refills via a new
// Range request. Redirects are followed (HTTP/HTTPS only, at most 10
// hops). Strict: a 200 for a ranged request, a malformed or inconsistent
// Content-Range, a changed or disappearing ETag/Last-Modified/total, a
// redirect that changes the effective resource, an overflowing range or
// seek, or a truncated body fails with a classified error instead of
// corrupting the stream; every transfer stays bounded to the requested
// window. Error strings never echo the URL (it may carry
// credentials/signatures) and server-supplied header values are capped to
// printable text.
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
    // Stable digest of the bytes behind the open resource: scheme+origin after
    // redirects, effective path, total length when the server gave one and a
    // strong validator when present. The query string, any userinfo and the
    // header text itself never reach it, so it is safe to publish. Empty when
    // neither a length nor a strong validator was observed: "unknown" stays
    // unknown instead of becoming a weak identity to resume against.
    std::string resourceIdentity() const;
    bool cancelled() const;
    int64_t size() const;
private:
    std::unique_ptr<RangeImpl> impl_;
    AVIOContext* ctx_ = nullptr;
};
} // namespace player
