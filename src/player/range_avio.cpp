#include "player/range_avio.hpp"
#include <cctype>
#include <string>

namespace player {
namespace {
// Lower-cased scheme of an absolute URL, "" when it has none. Scheme names are
// case-insensitive (RFC 3986 3.1).
std::string urlScheme(const std::string& url) {
    const auto end = url.find("://");
    if (end == std::string::npos) return {};
    std::string scheme = url.substr(0, end);
    for (char& c : scheme) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return scheme;
}
} // namespace

bool RangeAvio::secureLocator(const std::string& url) { return urlScheme(url) == "https"; }

bool RangeAvio::redirectHopAllowed(bool secureLocator, const std::string& nextUrl) {
    return !secureLocator || RangeAvio::secureLocator(nextUrl);
}
} // namespace player

#ifdef SILO_HAVE_LIBCURL
#define __STDC_CONSTANT_MACROS
extern "C" {
#include <libavformat/avformat.h>
#include <libavutil/error.h>
#include <libavutil/mem.h>
}
#include <curl/curl.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#ifndef ENOSUP
#define ENOSUP ENOTSUP
#endif
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "ether/direct_play_renewal.hpp"
#include "media/redact.hpp"
#include "player/artifact_hash.hpp"

namespace player {
namespace {

// One validated range window. Evidence: a fresh TLS connection per 256 KiB
// window delivered 6.8 Mbit/s on the device, so a 90.9 Mbit/s remux needed
// roughly 17 windows/s; 2 MiB carries ~0.18 s of that stream per round trip.
// With the one prefetched successor this bounds an attempt at 4 MiB resident.
constexpr int64_t kWindow = 2 * 1024 * 1024;
constexpr long kMaxRedirects = 10;
constexpr int64_t kMaxErrorField = 64;
// Rolling average horizon: the last N validated transfers.
constexpr size_t kRollingWindows = 8;

// Per-response facts, reset on every status line so a redirect hop cannot
// leak its Content-Range/validators into the final response.
struct ResponseMeta {
    int status = 0;
    std::string contentRange;
    bool contentRangeSeen = false;
    bool conflictingContentRange = false;
    std::string etag;
    bool etagSeen = false;
    bool conflictingEtag = false;
    std::string lastModified;
    std::string contentEncoding;
    bool nonIdentityEncodingSeen = false;
    std::string retryAfter;
    int64_t contentLength = -1;
};

struct TransferSink {
    std::vector<uint8_t> body;
    const ResponseMeta* meta = nullptr;
    std::stop_token stop;
    const std::atomic<bool>* abort = nullptr;
    size_t cap = 0;
    bool overflow = false;
};

// Cancellation reaches curl through either the attempt's stop token or the
// internal abort flag (a seek that superseded the transfer). Both are checked
// by the write and progress callbacks, so neither waits for a body to finish.
struct TransferControl {
    std::stop_token stop;
    const std::atomic<bool>* abort = nullptr;
};

enum class FetchOutcome { Ok, Cancelled, Refused, Overflow, TerminalTransport, TransientTransport };

struct RangeInfo {
    int64_t start = -1;
    int64_t end = -1;
    int64_t total = -1; // -1 when the response used "*"
    bool ok = false;
};

size_t writeCb(void* p, size_t n, size_t m, void* u) {
    auto* s = static_cast<TransferSink*>(u);
    if (s->stop.stop_requested() || (s->abort && s->abort->load())) return 0; // abort
    if (s->meta->status == 200) return 0;        // abort: whole-body response
    const size_t bytes = n * m;
    if (s->meta->status >= 300) return bytes; // redirects and error pages are not media
    if (bytes > s->cap - s->body.size()) {
        s->overflow = true;
        return 0; // abort: server sent more than the requested window
    }
    const auto* c = static_cast<const uint8_t*>(p);
    s->body.insert(s->body.end(), c, c + bytes);
    return bytes;
}

int xferinfoCb(void* u, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
    const auto* c = static_cast<const TransferControl*>(u);
    return c->stop.stop_requested() || (c->abort && c->abort->load()) ? 1 : 0;
}

int64_t parseLength(const std::string& v) {
    int64_t n = 0;
    for (char ch : v) {
        if (ch < '0' || ch > '9') return -1;
        if (n > (std::numeric_limits<int64_t>::max() - (ch - '0')) / 10) return -1;
        n = n * 10 + (ch - '0');
    }
    return n;
}

// Retry-After delta-seconds or HTTP-date (RFC 9110 10.2.3). Returns
// milliseconds, 0 when absent or unparseable, capped to 300 s (callers still
// enforce the monotonic refill deadline and never extend it).
int64_t retryAfterMs(const std::string& value) {
    if (value.empty()) return 0;
    const int64_t seconds = parseLength(value);
    if (seconds > 0) {
        const int64_t capped = seconds > 300 ? 300 : seconds;
        return capped * 1000LL;
    }
    const time_t target = curl_getdate(value.c_str(), nullptr);
    if (target == static_cast<time_t>(-1)) return 0;
    const time_t now = std::time(nullptr);
    if (target <= now) return 0;
    const int64_t delta = static_cast<int64_t>(target - now);
    const int64_t capped = delta > 300 ? 300 : delta;
    return capped * 1000LL;
}

// Checked int64 addition; false when a + b would overflow.
bool addChecked(int64_t a, int64_t b, int64_t& out) {
    return !__builtin_add_overflow(a, b, &out);
}

// scheme://authority of an absolute URL (empty when it has none). Query and
// fragment are excluded because they can carry a per-request signature.
std::string urlOrigin(const std::string& url) {
    const auto schemeEnd = url.find("://");
    if (schemeEnd == std::string::npos) return {};
    const auto authEnd = url.find_first_of("/?#", schemeEnd + 3);
    return url.substr(0, authEnd);
}

// Path of an absolute URL without query/fragment.
std::string urlPath(const std::string& url) {
    const auto schemeEnd = url.find("://");
    if (schemeEnd == std::string::npos) return {};
    const auto begin = url.find('/', schemeEnd + 3);
    if (begin == std::string::npos) return "/";
    const auto end = url.find_first_of("?#", begin);
    return url.substr(begin, end == std::string::npos ? std::string::npos : end - begin);
}

// scheme://host:port of an absolute URL, without the userinfo in front of the
// authority (it may carry credentials).
std::string urlOriginWithoutUserinfo(const std::string& url) {
    std::string origin = urlOrigin(url);
    const auto schemeEnd = origin.find("://");
    if (schemeEnd == std::string::npos) return origin;
    const auto at = origin.rfind('@');
    if (at == std::string::npos || at < schemeEnd + 3) return origin;
    return origin.substr(0, schemeEnd + 3) + origin.substr(at + 1);
}

// RFC 9110 8.8.3 entity-tag syntax with no weakness marker. A bare token, a
// weak tag (W/"..."), surrounding whitespace or any embedded quote is not a
// strong validator and must never upgrade an attempt to a verified identity.
bool strongValidator(const std::string& etag) {
    if (etag.size() < 2 || etag.front() != '"' || etag.back() != '"') return false;
    for (size_t i = 1; i + 1 < etag.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(etag[i]);
        const bool etagc = c == 0x21 || (c >= 0x23 && c <= 0x7E) || c >= 0x80;
        if (!etagc) return false;
    }
    return true;
}

// Content-Encoding is identity only when absent or explicitly "identity".
// Any coding (gzip, br, ...) means the wire bytes are not the media bytes the
// Content-Range/ETag describe.
bool identityContentEncoding(const std::string& value) {
    std::string v;
    v.reserve(value.size());
    for (char ch : value) {
        if (ch != ' ' && ch != '\t' && ch != '\r' && ch != '\n')
            v.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    return v.empty() || v == "identity";
}

size_t headerCb(char* p, size_t n, size_t m, void* u) {
    auto* hs = static_cast<ResponseMeta*>(u);
    const std::string line(p, n * m);
    std::string low = line;
    for (auto& ch : low) ch = (char)std::tolower((unsigned char)ch);
    if (low.rfind("http/", 0) == 0) {
        // New response (redirect hop or final): drop the previous response's
        // metadata so only the final hop is validated.
        *hs = ResponseMeta{};
        const auto sp = low.find(' ');
        if (sp != std::string::npos) hs->status = (int)parseLength(low.substr(sp + 1, 3));
        return n * m;
    }
    const auto value = [&](const char* key) {
        std::string v = line.substr(std::strlen(key));
        while (!v.empty() && (v.back() == '\r' || v.back() == '\n' || v.back() == ' ')) v.pop_back();
        while (!v.empty() && v.front() == ' ') v.erase(v.begin());
        return v;
    };
    if (low.rfind("content-range:", 0) == 0) {
        const auto cr = value("content-range:");
        if (hs->contentRangeSeen && hs->contentRange != cr) hs->conflictingContentRange = true;
        hs->contentRangeSeen = true;
        hs->contentRange = cr;
    }
    else if (low.rfind("etag:", 0) == 0) {
        const auto tag = value("etag:");
        if (hs->etagSeen && hs->etag != tag) hs->conflictingEtag = true;
        hs->etagSeen = true;
        hs->etag = tag;
    }
    else if (low.rfind("last-modified:", 0) == 0) hs->lastModified = value("last-modified:");
    else if (low.rfind("content-encoding:", 0) == 0) {
        const auto enc = value("content-encoding:");
        if (!identityContentEncoding(enc)) hs->nonIdentityEncodingSeen = true;
        hs->contentEncoding = enc;
    }
    else if (low.rfind("retry-after:", 0) == 0) hs->retryAfter = value("retry-after:");
    else if (low.rfind("content-length:", 0) == 0) hs->contentLength = parseLength(value("content-length:"));
    return n * m;
}

// Overflow-safe electronic-grade parse of "bytes START-END/TOTAL|*".
bool parseDigits(const char*& p, const char* end, int64_t& out) {
    if (p >= end || !std::isdigit((unsigned char)*p)) return false;
    int64_t v = 0;
    while (p < end && std::isdigit((unsigned char)*p)) {
        const int d = *p - '0';
        if (v > (std::numeric_limits<int64_t>::max() - d) / 10) return false;
        v = v * 10 + d;
        ++p;
    }
    out = v;
    return true;
}

RangeInfo parseContentRange(const std::string& cr) {
    RangeInfo info;
    const char* p = cr.c_str();
    const char* end = p + cr.size();
    for (char want : std::string_view("bytes")) {
        if (p >= end || std::tolower((unsigned char)*p) != want) return info;
        ++p;
    }
    if (p >= end || *p != ' ') return info;
    ++p;
    if (!parseDigits(p, end, info.start)) return info;
    if (p >= end || *p != '-') return info;
    ++p;
    if (!parseDigits(p, end, info.end)) return info;
    if (p >= end || *p != '/') return info;
    ++p;
    if (p < end && *p == '*') {
        ++p;
    } else if (!parseDigits(p, end, info.total)) {
        return info;
    }
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\r')) ++p;
    info.ok = p == end && info.end >= info.start;
    return info;
}

std::string shortField(const std::string& v) {
    // Header values are server-controlled: keep only printable ASCII so a
    // crafted value cannot inject control characters into errors or state.
    std::string out;
    out.reserve(v.size() < (size_t)kMaxErrorField ? v.size() : (size_t)kMaxErrorField);
    for (char ch : v) {
        if (out.size() >= (size_t)kMaxErrorField) break;
        const unsigned char c = (unsigned char)ch;
        out.push_back(c >= 0x20 && c < 0x7F ? ch : '?');
    }
    if (v.size() > out.size()) out += "...";
    return out;
}

} // namespace

struct RangeImpl {
    std::string url;
    std::vector<uint8_t> window;      // ranged mode: window the reader consumes
    int64_t windowPos = 0;            // file offset of window[0]
    int64_t pos = 0;
    uint8_t* avioBuf = nullptr;
    int httpCode = 0;
    int64_t size = -1;                // total from a validated Content-Range
    bool ranged = false;
    bool cancelled = false;
    std::stop_token stop;
    std::string etag;                 // strong validator, from the locator's responses
    std::string lastModified;
    // IDENTITY IS PINNED AT THE FIRST ACCEPTED WINDOW. A validator that only
    // appears on a later window says nothing about the bytes already read, so it
    // can guard the rest of the stream but can never upgrade this attempt.
    bool pinned = false;
    media::IdentityStrength pinnedStrength = media::IdentityStrength::Unknown;
    std::string pinnedEtag;           // empty unless pinnedStrength == Verified
    std::string pinnedContentKey;
    int64_t pinnedSize = -1;
    // LOCATOR CONTINUITY: the effective locator of the first window. Every
    // later window must resolve to the same one.
    std::string origin;
    std::string contentKey;
    // Transport policy of the locator open() was given, fixed there: a later
    // hop can never relax it.
    bool secure = false;
    // Strict Ether direct-play policy (see RangeAvio::RangePolicy).
    bool strict = false;
    // Grant-bound strict expectations (empty unless open() was given one).
    bool hasGrant = false;
    std::string grantMediaUrl;
    std::string grantOrigin;
    std::string grantContentKey;
    std::string grantEtag;
    int64_t grantLength = 0;
    std::string grantEncoding;
    bool grantVerified = false;
    std::string grantFailure;
    std::string lastError;
    std::function<bool()> readInterrupt;

    // Live grant renewal (endtoend-ruling §3.3). Only active for a grant-bound
    // open carrying a DirectPlayTransportControl; existing strict/no-control
    // calls keep their original behavior.
    bool liveRenewal = false;
    std::shared_ptr<RangeAvio::DirectPlayTransportControl> control;
    RangeAvio::GrantExpectations activeExpectations;
    std::unique_ptr<ether::DirectPlayRenewalCoordinator> renewal;
    uint64_t renewalAttempt = 0;
    std::optional<RangeAvio::GrantExpectations> pendingCandidate;
    bool probeAttempted = false;
    int64_t lastProbeSeekEpoch = 0;
    int64_t lastProbeOffset = -1;
    std::atomic<bool> probeAbort{false};
    bool grantTerminal = false;
    bool expirySignal = false;
    bool expiryConfigured = false;
    int64_t renewalDueAtNs = 0;
    bool refillMirrored = false;

    // ---- Adaptive two-lane transport state (all guarded by `m`) ----
    RangeAvio::TransportConfig transportConfig;
    AdaptiveTransportPolicy policy;
    bool pinnedIdentityEncoding = false;
    // Qualification windows start after the probe/open window.
    int64_t expectedSequentialStart = -1;
    bool transportTerminal = false;
    std::string transportTerminalError;
    uint64_t readEpoch = 1;

    // Once lane 2 has opened, the prefetch path switches to an ordered ahead
    // queue with at most two lanes in flight and bounded lookahead inside the
    // shared cache ceiling. Single-lane attempts never enter this mode.
    bool parallelQueue = false;
    struct QueuedWindow {
        int64_t start = 0;
        std::vector<uint8_t> body;
    };
    std::deque<QueuedWindow> ahead;
    std::map<int64_t, std::vector<uint8_t>> pendingWindows;
    struct ReservedRange {
        int64_t start = 0;
        int64_t end = 0;
        bool auxiliary = false;
        uint64_t jobId = 0;
    };
    std::map<int64_t, ReservedRange> reservedRanges;
    uint64_t nextJobId = 0;

    // Secondary lane thread: owns its own easy handle and only receives
    // immutable job snapshots. Completion is validated under `m` and fenced by
    // token/epoch/generation/requested range before entering pendingWindows.
    struct AuxJob {
        bool valid = false;
        uint64_t jobId = 0;
        int64_t start = 0;
        int64_t end = 0;
        uint64_t token = 0;
        uint64_t epoch = 0;
        uint64_t generation = 0;
        std::string url;
        bool secure = false;
        bool strict = false;
        bool ranged = false;
        bool hasGrant = false;
        std::string pinnedEtag;
        std::shared_ptr<std::atomic<bool>> abort;
    };
    CURL* easy2 = nullptr;
    std::thread lane2Thread;
    bool lane2ThreadStarted = false;
    bool lane2Stop = false;
    bool auxJobReady = false;
    bool auxInFlight = false;
    AuxJob auxRequest;
    uint64_t auxActiveJobId = 0;
    int lastAuxiliaryStatus = 0;
    // Policy observation cursors (updated under `m`).
    int64_t policyLastNowNs = 0;
    bool policyPrevEligible = false;
    int64_t policyIntervalMinRunway = 0;
    uint64_t policyLastContiguousBytes = 0;
    uint64_t policyLastWaitNs = 0;
    uint64_t policyLastRebuffers = 0;
    uint64_t contiguousValidatedBytes = 0;
    // Actual first-hole wait (time blocked waiting for the earliest missing
    // bytes), separate from tiny copy/adopt overhead in stats.waitNs.
    uint64_t firstHoleWaitNs = 0;

    // ONE ATTEMPT-OWNED EASY HANDLE. Every window and every redirect hop
    // reuses this one, so curl keeps its connection, DNS and TLS caches for
    // the attempt. It is only touched by open() and the worker below, never
    // concurrently.
    CURL* easy = nullptr;

    // READ-AHEAD. The worker fetches into `readyBody` while the reader copies
    // from `window`; with both resident an attempt holds at most 4 MiB.
    mutable std::mutex m;
    std::condition_variable cv;
    std::thread prefetch;
    bool shutdown = false;
    std::atomic<bool> abortTransfer{false};
    uint64_t windowToken = 0; // invalidates a transfer a seek superseded
    int64_t wantStart = -1;   // window the worker should fetch (-1 = none)
    uint64_t wantToken = 0;
    bool inFlight = false;
    bool ready = false;
    int64_t readyStart = -1;
    std::vector<uint8_t> readyBody;
    int readyError = 0;
    std::string readyDetail;

    RangeAvio::Stats stats;
    // Rolling throughput horizon (bytes, elapsed ns) of completed transfers.
    std::array<std::pair<uint64_t, uint64_t>, kRollingWindows> rolling{};
    size_t rollingCount = 0;
    size_t rollingNext = 0;
};

// Query parameters that carry authentication material only, and so may rotate
// between two requests for the same bytes. This is a CLOSED list of the two
// contracts this player accepts: an opaque/HMAC signature (`sig`, `signature`)
// and AWS Signature Version 4's own fields. A name matches exactly, never as a
// substring, and dropping one of these cannot change which object a server
// selects.
// Everything else stays, including `token`, `key`, `id`, `file` and any bare
// expiry: each of those can name the object, and the query of a signed link is
// content-selecting until its contract proves otherwise. Over-refusing a refill
// is safe; continuing over another resource's bytes is not.
bool isLocatorCredentialParam(const std::string& rawName) {
    std::string name = rawName;
    for (char& c : name) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    static const char* const kNames[] = {
        "sig", "signature",
        "x-amz-algorithm", "x-amz-credential", "x-amz-date", "x-amz-expires",
        "x-amz-security-token", "x-amz-signature", "x-amz-signedheaders",
    };
    for (const char* known : kNames)
        if (name == known) return true;
    return false;
}

// The part of an effective URL that selects the bytes: origin, path and every
// non-credential query parameter, in the order and repetition the server saw.
// Two responses can only be continuous when this key is equal, because a server
// may well read `?a=1&a=2` differently from `?a=2&a=1` — sorting the query
// would equate two request orders the server is free to distinguish.
std::string urlContentKey(const std::string& url) {
    std::string origin = urlOriginWithoutUserinfo(url);
    for (char& c : origin) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    const std::string path = urlPath(url);
    std::string query;
    const auto q = url.find('?');
    if (q != std::string::npos) {
        const auto frag = url.find('#', q);
        const std::string raw = url.substr(q + 1, frag == std::string::npos ? std::string::npos : frag - q - 1);
        std::size_t at = 0;
        while (at <= raw.size()) {
            const auto amp = raw.find('&', at);
            const std::string param = raw.substr(at, amp == std::string::npos ? std::string::npos : amp - at);
            if (!param.empty()) {
                const auto eq = param.find('=');
                if (eq == std::string::npos || !isLocatorCredentialParam(param.substr(0, eq))) {
                    if (!query.empty()) query.push_back('&');
                    query.append(param);
                }
            }
            if (amp == std::string::npos) break;
            at = amp + 1;
        }
    }
    return origin + "\n" + path + "\n" + query;
}

// What the observed facts are worth. A strong validator proves the bytes of
// the resource that issued it; a total on its own only says how many bytes
// arrived from one locator, which any other resource of that length matches.
static media::IdentityStrength strengthOf(const RangeImpl& im) {
    if (!im.pinned) return media::IdentityStrength::Unknown;
    return im.pinnedStrength;
}

// DURABLE MEDIA IDENTITY, as a digest of the facts behind an opened locator.
// The digest (never the facts) is what a caller publishes, so no header text or
// URL part leaves this file. The strength word is part of the input, so an
// uncertain identity can never hash to the same value as a verified one.
static std::string digestOf(const RangeImpl& im, media::IdentityStrength strength) {
    const bool verified = strength == media::IdentityStrength::Verified;
    const std::string facts = std::string(verified ? "verified" : "uncertain") + "\n" +
                              im.pinnedContentKey + "\n" + std::to_string(im.pinnedSize) + "\n" +
                              (verified ? im.pinnedEtag : std::string());
    return sha256Hex(facts.data(), facts.size());
}

int64_t steadyNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// The attempt's one easy handle (or the secondary lane's own handle). Stable
// options are set here; per-transfer data (Range, sink, metadata, error
// buffer, cancellation) is set by fetch().
static CURL* ensureHandle(CURL*& slot, const std::string& url, bool secure,
                          std::string& detail) {
    if (slot) return slot;
    CURL* c = curl_easy_init();
    if (!c) {
        detail = "curl_easy_init failed";
        return nullptr;
    }
    curl_easy_setopt(c, CURLOPT_URL, url.c_str());
    curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, xferinfoCb);
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_MAXREDIRS, kMaxRedirects);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 7L);
    // Abort silently stalled CDN sockets quickly so the retry loop reconnects
    // on a fresh TCP connection with plenty of headroom inside PlaybackCore's
    // 20s refill budget (allows up to 2 attempts inside one refill episode).
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 1024L);
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, 7L);
    curl_easy_setopt(c, CURLOPT_TCP_KEEPALIVE, 1L);
    curl_easy_setopt(c, CURLOPT_TCP_KEEPIDLE, 30L);
    curl_easy_setopt(c, CURLOPT_TCP_KEEPINTVL, 10L);
    curl_easy_setopt(c, CURLOPT_USERAGENT, "silo-webos-native/range-avio");
    // Only plain HTTP(S), and the locator's own scheme is a floor for every hop:
    // an https locator may not be redirected to http at any point of the chain.
    // curl then refuses the hop before it issues the request.
    curl_easy_setopt(c, CURLOPT_PROTOCOLS, (long)(CURLPROTO_HTTP | CURLPROTO_HTTPS));
    curl_easy_setopt(c, CURLOPT_REDIR_PROTOCOLS,
                     secure ? (long)CURLPROTO_HTTPS : (long)(CURLPROTO_HTTP | CURLPROTO_HTTPS));
    slot = c;
    return c;
}

struct FetchOptions {
    bool strict = false;
    bool ranged = false;
    bool hasGrant = false;
    bool secure = false;
    std::string pinnedEtag;
    std::string ifMatchOverride;
    bool hasIfMatchOverride = false;
};

// One Range GET into `body` on the supplied attempt handle. Returns the
// classified outcome; `detail` names the transport failure for a non-Ok result.
static FetchOutcome fetch(CURL*& handle, const FetchOptions& opts,
                          const std::string& requestUrl,
                          int64_t start, int64_t end,
                          std::vector<uint8_t>& body, long& http, ResponseMeta& meta,
                          std::string& detail, std::string& effective,
                          const TransferControl& control, int64_t timeoutMs) {
    if (control.stop.stop_requested() ||
        (control.abort && control.abort->load())) {
        return FetchOutcome::Cancelled;
    }
    std::string initDetail;
    CURL* c = ensureHandle(handle, requestUrl, opts.secure, initDetail);
    if (!c) {
        detail = initDetail;
        return FetchOutcome::TerminalTransport;
    }
    // Strict direct-play policy: after the initial window has validated the
    // pinned validator, every later request must carry it, so an origin cannot
    // silently serve different bytes under the same range.
    struct curl_slist* reqHeaders = nullptr;
    if (opts.strict && (opts.ranged || opts.hasIfMatchOverride)) {
        const std::string& pinnedEtag =
            opts.hasIfMatchOverride ? opts.ifMatchOverride : opts.pinnedEtag;
        if (!strongValidator(pinnedEtag)) {
            detail = "strict range policy: missing or invalid pinned ETag for If-Match";
            return FetchOutcome::TerminalTransport;
        }
        const std::string header = "If-Match: " + pinnedEtag;
        reqHeaders = curl_slist_append(nullptr, header.c_str());
        if (!reqHeaders) {
            detail = "curl_slist_append failed";
            return FetchOutcome::TerminalTransport;
        }
    }
    TransferSink sink;
    sink.meta = &meta;
    sink.stop = control.stop;
    sink.abort = control.abort;
    sink.cap = (size_t)(end - start + 1);
    char range[64];
    std::snprintf(range, sizeof(range), "%lld-%lld", (long long)start, (long long)end);
    std::string errbuf(CURL_ERROR_SIZE, '\0');
    // Per-transfer options only: the handle (and its connection cache) lives
    // for the whole attempt. The URL is set on every transfer because a live
    // grant rotation changes it while reusing the same easy handle (which is
    // only ever touched by the owning thread: never concurrently).
    const bool requestSecure = RangeAvio::secureLocator(requestUrl);
    curl_easy_setopt(c, CURLOPT_URL, requestUrl.c_str());
    curl_easy_setopt(c, CURLOPT_REDIR_PROTOCOLS,
                     requestSecure ? (long)CURLPROTO_HTTPS
                                   : (long)(CURLPROTO_HTTP | CURLPROTO_HTTPS));
    curl_easy_setopt(c, CURLOPT_RANGE, range);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, writeCb);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &sink);
    curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, headerCb);
    curl_easy_setopt(c, CURLOPT_HEADERDATA, &meta);
    curl_easy_setopt(c, CURLOPT_XFERINFODATA, &control);
    curl_easy_setopt(c, CURLOPT_ERRORBUFFER, errbuf.data());
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, reqHeaders);
    const int64_t boundedMs = timeoutMs < 1 ? 1 : timeoutMs;
    // Check a grant redirect before curl can forward If-Match or fetch
    // media from a third party. All hops share the original time budget.
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, opts.hasGrant ? 0L : 1L);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(boundedMs);
    CURLcode rc = CURLE_OK;
    bool refusedHop = false;
    for (long hop = 0;; ++hop) {
        const auto remaining = deadline - std::chrono::steady_clock::now();
        if (remaining <= std::chrono::steady_clock::duration::zero()) {
            rc = CURLE_OPERATION_TIMEDOUT;
            break;
        }
        curl_easy_setopt(c, CURLOPT_TIMEOUT_MS,
                         static_cast<long>(std::chrono::ceil<std::chrono::milliseconds>(remaining).count()));
        rc = curl_easy_perform(c);
        if (!opts.hasGrant || rc != CURLE_OK || meta.status < 300 || meta.status >= 400) break;
        char* url = nullptr;
        curl_easy_getinfo(c, CURLINFO_REDIRECT_URL, &url);
        const std::string next = url ? url : "";
        if (hop >= kMaxRedirects || next.empty() || urlOrigin(next) != urlOrigin(requestUrl) ||
            !RangeAvio::redirectHopAllowed(requestSecure, next)) {
            refusedHop = true;
            break;
        }
        rc = curl_easy_setopt(c, CURLOPT_URL, next.c_str());
        if (rc != CURLE_OK) break;
        meta = ResponseMeta{};
        sink.body.clear();
    }
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, (struct curl_slist*)nullptr);
    if (reqHeaders) curl_slist_free_all(reqHeaders);
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &http);
    char* effectiveUrl = nullptr;
    curl_easy_getinfo(c, CURLINFO_EFFECTIVE_URL, &effectiveUrl);
    if (effectiveUrl) effective = effectiveUrl;
    body = std::move(sink.body);
    if (control.stop.stop_requested() || (control.abort && control.abort->load()) ||
        rc == CURLE_ABORTED_BY_CALLBACK) {
        return FetchOutcome::Cancelled;
    }
    if (refusedHop) {
        detail = "redirect refused: untrusted or excessive grant redirect";
        return FetchOutcome::TerminalTransport;
    }
    if (meta.conflictingEtag && http == 206) {
        detail = "resource changed: conflicting ETag headers";
        return FetchOutcome::TerminalTransport;
    }
    if (meta.status == 200 || http == 200) {
        detail = opts.hasGrant
                     ? "STRICT_GRANT_RANGE_REFUSED: server ignored the Range request (HTTP 200)"
                     : "server ignored the Range request (HTTP 200): refusing an unbounded download";
        return FetchOutcome::Refused;
    }
    if (sink.overflow) {
        detail = "response exceeded the requested range window";
        return FetchOutcome::Overflow;
    }
    if (rc != CURLE_OK) {
        if (rc == CURLE_UNSUPPORTED_PROTOCOL && opts.secure) {
            // curl refused a hop rather than downgrade the locator's transport.
            detail = "redirect refused: an https locator may not continue over http";
            return FetchOutcome::TerminalTransport;
        }
        if (rc == CURLE_TOO_MANY_REDIRECTS || rc == CURLE_URL_MALFORMAT ||
            rc == CURLE_OUT_OF_MEMORY) {
            detail = std::string("curl: ") + media::redactText(errbuf);
            return FetchOutcome::TerminalTransport;
        }
        const bool cut = rc == CURLE_PARTIAL_FILE || rc == CURLE_GOT_NOTHING || rc == CURLE_RECV_ERROR;
        detail = std::string(cut ? "truncated or disconnected: " : "curl: ") + media::redactText(errbuf);
        return FetchOutcome::TransientTransport;
    }
    return FetchOutcome::Ok;
}

constexpr int kRenewalDeferred = -1234567;
constexpr int kAuxiliaryParked = -1234568;

// Immutable snapshot for one fetch attempt. Primary fetches rebuild it under
// the lock before each retry; the auxiliary lane keeps the snapshot taken when
// its job was dispatched, so a renewal rotation cannot alter an old-gen read.
struct FetchSnapshot {
    std::string url;
    bool secure = false;
    bool strict = false;
    bool ranged = false;
    bool hasGrant = false;
    std::string pinnedEtag;
    uint64_t generation = 0;
    bool forceIfMatch = false;
    std::string ifMatchEtag;
};

int64_t liveNowNs(RangeImpl* im) {
    if (im->activeExpectations.clockNs) return im->activeExpectations.clockNs();
    if (im->transportConfig.clockNs) return im->transportConfig.clockNs();
    if (im->control && im->control->hasClock()) return im->control->nowNs();
    return steadyNs();
}

media::DirectPlayBinding bindingFromExpectations(RangeImpl* im,
                                                 const RangeAvio::GrantExpectations& exp,
                                                 uint64_t generation) {
    media::DirectPlayBinding b;
    b.revision = 1;
    b.scopeKey = "range-avio";
    b.itemId = exp.itemId.empty() ? std::string("item") : exp.itemId;
    b.selection = exp.selection.empty() ? std::string("explicit") : exp.selection;
    b.editionId = exp.editionId.empty() ? std::string("edition") : exp.editionId;
    b.representationId = exp.representationId.empty() ? std::string("representation")
                                                      : exp.representationId;
    b.byteLength = exp.byteLength;
    b.contentEncoding = exp.contentEncoding;
    b.etagFingerprint = sha256Hex(exp.strongEtag.data(), exp.strongEtag.size()).substr(0, 16);
    b.grantId = exp.grantId.empty() ? std::string("g_live") : exp.grantId;
    b.grantGeneration = generation == 0 ? 1 : generation;
    b.mediaUrl = exp.mediaUrl;
    b.strongEtag = exp.strongEtag;
    b.renewalHandle = exp.renewalHandle.empty() ? std::string("rh_live_placeholder") : exp.renewalHandle;
    b.expiresAt = exp.expiresAt;
    b.serverTime = exp.serverTime;
    return b;
}

ether::DirectPlayGrant grantFromExpectations(const RangeAvio::GrantExpectations& exp) {
    ether::DirectPlayGrant g;
    g.revision = ether::kDirectPlayGrantRevision;
    g.grantId = exp.grantId;
    g.kind = "direct_original";
    g.selection = exp.selection.empty() ? std::string("explicit") : exp.selection;
    g.itemId = exp.itemId;
    g.editionId = exp.editionId;
    g.representationId = exp.representationId;
    g.byteLength = exp.byteLength;
    g.strongEtag = exp.strongEtag;
    g.contentEncoding = exp.contentEncoding;
    g.mediaUrl = exp.mediaUrl;
    g.expiresAt = exp.expiresAt;
    g.serverTime = exp.serverTime;
    g.renewalHandle = exp.renewalHandle;
    return g;
}

std::string redactLiveDetail(const std::string& detail) {
    if (detail.empty()) return {};
    std::string text = detail;
    std::size_t at = 0;
    while ((at = text.find("://", at)) != std::string::npos) {
        std::size_t begin = at;
        while (begin > 0 &&
               (std::isalnum(static_cast<unsigned char>(text[begin - 1])) ||
                text[begin - 1] == '+' || text[begin - 1] == '-' || text[begin - 1] == '.')) {
            --begin;
        }
        std::size_t end = at + 3;
        while (end < text.size() && text[end] != ' ' && text[end] != '\t' &&
               text[end] != '\r' && text[end] != '\n' && text[end] != '"' &&
               text[end] != '\'' && text[end] != '<' && text[end] != '>' &&
               text[end] != '{' && text[end] != '}' && text[end] != '`')
            ++end;
        text.replace(begin, end - begin, "***");
        at = begin + 3;
    }
    return media::redactText(text);
}

void publishLiveStatusLocked(RangeImpl* im, bool inFlight, const std::string& reason = {},
                             const std::string& detail = {}) {
    if (!im->control) return;
    RangeAvio::DirectPlayTransportControl::Status status;
    status.valid = true;
    status.attempt = im->renewalAttempt;
    status.grantGeneration = im->renewal ? im->renewal->grantGeneration() : 1;
    status.renewals = im->renewal ? im->renewal->renewalsCompleted() : 0;
    status.renewalInFlight = inFlight;
    status.reasonCode = reason;
    status.detail = redactLiveDetail(detail);
    im->control->publishStatus(status);
}

void setLiveTerminalLocked(RangeImpl* im, const std::string& reason,
                           const std::string& detail) {
    im->grantTerminal = true;
    im->grantFailure = reason.empty() ? std::string("DIRECT_PLAY_UNAVAILABLE") : reason;
    im->lastError = im->grantFailure;
    if (!detail.empty()) im->lastError += ": " + redactLiveDetail(detail);
    im->ready = false;
    im->readyBody.clear();
    im->readyError = AVERROR(EIO);
    im->readyDetail = im->lastError;
    im->window.clear();
    im->wantStart = -1;
    im->wantToken = im->windowToken;
    im->probeAbort.store(true);
    if (im->auxRequest.abort) im->auxRequest.abort->store(true);
    im->auxActiveJobId = 0;
    im->auxRequest.valid = false;
    im->auxJobReady = false;
    im->reservedRanges.clear();
    im->ahead.clear();
    im->pendingWindows.clear();
    publishLiveStatusLocked(im, false, im->grantFailure, detail);
    im->cv.notify_all();
}

bool syncRefillDeadlineLocked(RangeImpl* im, int64_t now) {
    if (!im->control || !im->renewal) return true;
    const bool active = im->control->refillActive();
    if (active && !im->refillMirrored) {
        im->renewal->beginRefillDeadline(im->control->refillStartedNs());
        im->refillMirrored = true;
    } else if (!active && im->refillMirrored) {
        im->renewal->endRefillDeadline();
        im->refillMirrored = false;
    }
    if (active) {
        const ether::DirectPlayRenewalDecision d = im->renewal->onDeadlineCheck(now);
        if (d.action == ether::DirectPlayRenewalAction::StopFailure) {
            setLiveTerminalLocked(im, d.reasonCode, d.detail);
            return false;
        }
    }
    return true;
}

bool renewalDueLocked(RangeImpl* im, int64_t now) {
    // All remaining bytes are already verified. There is no legal range
    // starting at EOF to probe. Seeking outside clears the window and wakes us.
    if (im->grantLength > 0 &&
        (im->pos >= im->grantLength ||
         (im->pos >= im->windowPos &&
          im->grantLength - im->windowPos == static_cast<int64_t>(im->window.size()))))
        return false;
    if (im->expirySignal) return true;
    if (!im->expiryConfigured) return false;
    return now >= im->renewalDueAtNs;
}

void configureExpiryFromExpectations(RangeImpl* im, const RangeAvio::GrantExpectations& exp,
                                     int64_t now) {
    im->expiryConfigured = false;
    im->renewalDueAtNs = 0;
    if (exp.deadlineSteadyNs > 0) {
        const int64_t remaining = exp.deadlineSteadyNs - now;
        int64_t lead = exp.renewalLeadNs < 0 ? 0 : exp.renewalLeadNs;
        const int64_t quarter = remaining > 0 ? remaining / 4 : 0;
        if (lead > quarter) lead = quarter;
        im->expiryConfigured = true;
        im->renewalDueAtNs = exp.deadlineSteadyNs - lead;
        return;
    }
    int64_t ttlNs = exp.remainingTtlNs;
    if (ttlNs <= 0 && !exp.expiresAt.empty() && !exp.serverTime.empty()) {
        int64_t expiresUnix = 0, serverUnix = 0;
        if (ether::parseRfc3339Utc(exp.expiresAt, expiresUnix) &&
            ether::parseRfc3339Utc(exp.serverTime, serverUnix) && expiresUnix > serverUnix) {
            ttlNs = (expiresUnix - serverUnix) * 1000LL * 1000 * 1000;
        }
    }
    if (ttlNs <= 0) return;
    int64_t lead = exp.renewalLeadNs < 0 ? 0 : exp.renewalLeadNs;
    // Just ahead of expiry: for very short TTLs the lead shrinks with the
    // lifetime so renewal does not fire at open on a healthy grant.
    const int64_t quarter = ttlNs / 4;
    if (quarter <= 0) return;
    if (lead > quarter) lead = quarter;
    im->expiryConfigured = true;
    im->renewalDueAtNs = now + ttlNs - lead;
}

// Fetch and validate one window starting at `start`. `token` identifies the
// request: a seek advances it, so a transfer whose result arrives after the
// seek is discarded instead of being published as the new position's window.
// On success `body` holds the validated bytes and continuity/validator state has
// been advanced; placement (current window or read-ahead slot) is up to the
// caller. The caller must not hold `im->m`.
static int fetchAndValidate(RangeImpl* im, int64_t start, uint64_t token,
                            std::vector<uint8_t>& body, std::string& error,
                            bool countQualification = true,
                            bool auxiliary = false,
                            uint64_t jobEpoch = 0,
                            CURL** handleOverride = nullptr,
                            const std::atomic<bool>* abortFlagOverride = nullptr,
                            const FetchSnapshot* fixedSnapshot = nullptr,
                            int64_t* retryAfterOut = nullptr,
                            int* auxStatusOut = nullptr) {
    int64_t end = 0;
    int64_t liveSeekEpoch = 0;
    uint64_t liveGeneration = 0;
    uint64_t liveAttempt = 0;
    CURL*& easyHandle = handleOverride != nullptr ? *handleOverride : im->easy;
    const std::atomic<bool>* abortFlag =
        abortFlagOverride != nullptr ? abortFlagOverride : &im->abortTransfer;
    {
        std::lock_guard<std::mutex> lk(im->m);
        if (im->stop.stop_requested()) {
            im->cancelled = true;
            im->lastError = "cancelled";
            error = im->lastError;
            return AVERROR_EXIT;
        }
        if (im->grantTerminal || im->transportTerminal) {
            error = im->lastError;
            return AVERROR(EIO);
        }
        if (auxiliary && token != im->windowToken) return AVERROR_EXIT;
        if (auxiliary && jobEpoch != 0 && jobEpoch != im->readEpoch)
            return AVERROR_EXIT;
        if (!addChecked(start, kWindow - 1, end)) {
            // A wrapped end would look like EOF and be reported as a clean end.
            im->lastError = "range window overflows at offset " + std::to_string(start);
            error = im->lastError;
            return AVERROR(EIO);
        }
        if (im->size >= 0 && end >= im->size) end = im->size - 1;
        if (end < start) return AVERROR_EOF;
        if (im->liveRenewal && im->renewal) {
            const int64_t now = liveNowNs(im);
            if (!syncRefillDeadlineLocked(im, now)) {
                error = im->lastError;
                return AVERROR(EIO);
            }
            if (im->renewal->renewalInFlight() || renewalDueLocked(im, now))
                return kRenewalDeferred;
            if (fixedSnapshot && fixedSnapshot->generation != 0 &&
                fixedSnapshot->generation != im->renewal->grantGeneration())
                return AVERROR_EXIT;
            if (!im->renewal->beginRangeRequest(start, end)) {
                if (im->renewal->stopped() || im->grantTerminal) {
                    error = im->lastError;
                    return AVERROR(EIO);
                }
                return kRenewalDeferred;
            }
            liveSeekEpoch = im->renewal->seekEpoch();
            liveGeneration = im->renewal->grantGeneration();
            liveAttempt = im->renewal->attempt();
        }
        if (auxiliary && token != im->windowToken) return AVERROR_EXIT;
        if (auxiliary && jobEpoch != 0 && jobEpoch != im->readEpoch)
            return AVERROR_EXIT;
    }

    TransferControl control{im->stop, abortFlag};
    // Retry policy: at most kMaxAttempts attempts for the same byte range. The
    // wait between attempts doubles from 200 ms, capped at 1600 ms, and the
    // whole attempt (each transfer plus every backoff wait) stays within
    // kAttemptBudgetNs so a dead or trickling origin cannot hang playback for
    // one 60 s timeout per retry. A retry reuses the attempt-owned easy handle
    // and the same Range and re-runs every response validation below.
    // The auxiliary lane makes one attempt per job and reports throttling /
    // transient failure to the adaptive policy for a bounded backoff.
    constexpr int kMaxAttempts = 4;
    constexpr int64_t kBackoffBaseMs = 200;
    constexpr int64_t kBackoffCapMs = 1600;
    constexpr int64_t kAttemptBudgetNs = 60 * 1000 * 1000 * 1000LL;
    const int64_t retryBegan = steadyNs();
    const int64_t retryDeadline = retryBegan + kAttemptBudgetNs;
    int attempts = 0;
    bool hadTransient = false;
    for (;;) {
        const int64_t remainingNs = retryDeadline - steadyNs();
        if (remainingNs <= 0) {
            if (auxiliary) {
                if (auxStatusOut) *auxStatusOut = 0;
                return kAuxiliaryParked;
            }
            std::lock_guard<std::mutex> lk(im->m);
            im->lastError = "range " + std::to_string(start) + "-" + std::to_string(end) +
                            " failed after " + std::to_string(attempts) +
                            " attempts: transfer budget exhausted";
            error = im->lastError;
            return AVERROR(EIO);
        }
        int64_t timeoutBudgetMs = (remainingNs + 999999) / 1000000;
        FetchSnapshot snapshot;
        if (fixedSnapshot != nullptr) {
            snapshot = *fixedSnapshot;
            if (auxiliary) timeoutBudgetMs = std::min<int64_t>(timeoutBudgetMs, 10000);
        } else {
            std::lock_guard<std::mutex> lk(im->m);
            snapshot.url = im->url;
            snapshot.secure = RangeAvio::secureLocator(im->url);
            snapshot.strict = im->strict;
            snapshot.ranged = im->ranged;
            snapshot.hasGrant = im->hasGrant;
            snapshot.pinnedEtag = im->etag;
            snapshot.generation = (im->liveRenewal && im->renewal)
                                      ? im->renewal->grantGeneration()
                                      : 0;
        }
        if (im->liveRenewal && im->renewal) {
            std::lock_guard<std::mutex> lk(im->m);
            if (im->grantTerminal || im->transportTerminal) {
                error = im->lastError;
                return AVERROR(EIO);
            }
            const int64_t now = liveNowNs(im);
            if (!syncRefillDeadlineLocked(im, now)) {
                error = im->lastError;
                return AVERROR(EIO);
            }
            if (im->renewal->renewalInFlight() || renewalDueLocked(im, now))
                return kRenewalDeferred;
            if (im->expiryConfigured) {
                const int64_t untilDueNs = im->renewalDueAtNs - now;
                if (untilDueNs <= 0) return kRenewalDeferred;
                const int64_t untilDueMs = (untilDueNs + 999999) / 1000000;
                if (untilDueMs < timeoutBudgetMs) timeoutBudgetMs = untilDueMs;
            }
        }
        ++attempts;
        std::vector<uint8_t> got;
        long http = 0;
        ResponseMeta meta;
        std::string detail;
        std::string effective;
        const int64_t began = steadyNs();
        const int64_t timeoutMs = timeoutBudgetMs < 1 ? 1 : timeoutBudgetMs;
        FetchOptions fetchOpts;
        fetchOpts.strict = snapshot.strict;
        fetchOpts.ranged = snapshot.ranged;
        fetchOpts.hasGrant = snapshot.hasGrant;
        fetchOpts.secure = snapshot.secure;
        fetchOpts.pinnedEtag = snapshot.pinnedEtag;
        if (snapshot.forceIfMatch) {
            fetchOpts.hasIfMatchOverride = true;
            fetchOpts.ifMatchOverride = snapshot.ifMatchEtag;
        }
        const FetchOutcome outcome =
            fetch(easyHandle, fetchOpts, snapshot.url, start, end, got, http, meta, detail,
                  effective, control, timeoutMs);
        const int64_t elapsed = steadyNs() - began;

        bool transient = false;
        std::string transientReason;
        int64_t delayMs = 0;
        {
            std::lock_guard<std::mutex> lk(im->m);
            if (!auxiliary) im->httpCode = (int)http;
            if (token != im->windowToken) {
                // A seek superseded this transfer: its position belongs to a
                // window the reader no longer wants, so nothing from it may be
                // published.
                return AVERROR_EXIT;
            }
            if (auxiliary && jobEpoch != 0 && jobEpoch != im->readEpoch)
                return AVERROR_EXIT;
            if (auxiliary && fixedSnapshot && fixedSnapshot->generation != 0 &&
                im->liveRenewal && im->renewal &&
                fixedSnapshot->generation != im->renewal->grantGeneration())
                return AVERROR_EXIT;
            if (im->grantTerminal || im->transportTerminal) {
                error = im->lastError;
                return AVERROR(EIO);
            }
            const auto markTerminal = [&](const std::string& message) {
                im->lastError = message;
                if (im->hasGrant && message.rfind("STRICT_GRANT_", 0) == 0)
                    im->grantFailure = message;
                im->transportTerminal = true;
                im->transportTerminalError = message;
                if (im->hasGrant) im->grantTerminal = true;
                im->ahead.clear();
                im->pendingWindows.clear();
                if (im->control)
                    publishLiveStatusLocked(im, false, im->grantFailure, message);
                im->cv.notify_all();
                error = im->lastError;
                return AVERROR(EIO);
            };
            const auto failTerminal = [&](const std::string& message) {
                return markTerminal(message);
            };
            const auto rangeFail = [&](const std::string& message) {
                return failTerminal(im->hasGrant
                                        ? "STRICT_GRANT_RANGE_REFUSED: " + message
                                        : message);
            };
            const auto auxPark = [&](int status, const std::string& why) {
                im->lastAuxiliaryStatus = status;
                if (retryAfterOut) *retryAfterOut = retryAfterMs(meta.retryAfter);
                if (auxStatusOut) *auxStatusOut = status;
                error = why;
                return kAuxiliaryParked;
            };
            switch (outcome) {
                case FetchOutcome::Cancelled:
                    if (auxiliary) {
                        if (im->stop.stop_requested()) {
                            im->cancelled = true;
                            im->lastError = "cancelled";
                            error = im->lastError;
                        }
                        return AVERROR_EXIT;
                    }
                    if (im->stop.stop_requested()) im->cancelled = true;
                    im->lastError = "cancelled";
                    error = im->lastError;
                    return AVERROR_EXIT;
                case FetchOutcome::Refused:
                case FetchOutcome::Overflow:
                    if (auxiliary) return auxPark((int)http, detail);
                    return failTerminal(detail);
                case FetchOutcome::TerminalTransport:
                    if (auxiliary) {
                        if (detail.find("redirect") != std::string::npos ||
                            detail.find("downgrade") != std::string::npos ||
                            detail.find("missing or invalid pinned") != std::string::npos)
                            return failTerminal(detail + " (HTTP " + std::to_string(http) + ")");
                        return auxPark((int)http, detail + " (HTTP " + std::to_string(http) + ")");
                    }
                    return failTerminal(detail + " (HTTP " + std::to_string(http) + ")");
                case FetchOutcome::TransientTransport:
                    if (auxiliary)
                        return auxPark((int)http, detail + " (HTTP " + std::to_string(http) + ")");
                    transient = true;
                    hadTransient = true;
                    transientReason = detail + " (HTTP " + std::to_string(http) + ")";
                    break;
                case FetchOutcome::Ok:
                    if (http != 206) {
                        // 400 is ambiguous on this CDN. On a later window of an
                        // already-accepted representation it is treated as
                        // transient (a delayed or edge-refused range); on the
                        // first window it means the request itself is wrong and
                        // is terminal. 403/404/410 and all other non-206 statuses
                        // are terminal: the representation is gone or refused.
                        const bool firstWindow = !im->ranged;
                        const bool transientStatus =
                            http == 408 || http == 425 || http == 429 ||
                            (http >= 500 && http <= 599) ||
                            (http == 400 && !firstWindow);
                        if (transientStatus) {
                            if (auxiliary)
                                return auxPark((int)http, "HTTP " + std::to_string(http));
                            transient = true;
                            hadTransient = true;
                            transientReason = "HTTP " + std::to_string(http);
                            break;
                        }
                        if (auxiliary && http != 401 && http != 403 && http != 404 &&
                            http != 410 && http != 412) {
                            // An unusable auxiliary status is discarded; the
                            // validated primary route stays.
                            return auxPark((int)http, "HTTP " + std::to_string(http));
                        }
                        if (im->hasGrant) {
                            if (http == 412) {
                                if (im->liveRenewal && im->renewal) {
                                    ether::DirectPlayRangeValidation bad;
                                    bad.ok = false;
                                    bad.requestedStart = start;
                                    bad.requestedEnd = end;
                                    bad.reasonCode = "STRICT_GRANT_HTTP_412";
                                    const auto d = im->renewal->onRangeComplete(
                                        liveAttempt, liveSeekEpoch, liveGeneration, start, end,
                                        bad, liveNowNs(im));
                                    if (d.action == ether::DirectPlayRenewalAction::StopFailure) {
                                        setLiveTerminalLocked(im, d.reasonCode, d.detail);
                                        error = im->lastError;
                                        return AVERROR(EIO);
                                    }
                                }
                                return failTerminal(
                                    "STRICT_GRANT_HTTP_412: origin rejected If-Match or "
                                    "validator changed");
                            }
                            if (http == 403 && im->liveRenewal && im->renewal) {
                                const int64_t now = liveNowNs(im);
                                const bool nearExpiry =
                                    (im->expiryConfigured && now >= im->renewalDueAtNs) ||
                                    (im->control && im->control->refillActive() &&
                                     now >= im->control->refillDeadlineNs());
                                if (nearExpiry) {
                                    // A 403 near the grant's conservative expiry is a
                                    // recognised provider expiry signal: request renewal
                                    // once. A generic 403 stays terminal AUTH_REVOKED.
                                    im->expirySignal = true;
                                    return kRenewalDeferred;
                                }
                            }
                            if (http == 401 || http == 403)
                                return failTerminal(
                                    "STRICT_GRANT_MEDIA_AUTH_REFUSED: origin refused HTTP " +
                                    std::to_string(http));
                            return failTerminal(
                                "STRICT_GRANT_RANGE_REFUSED: HTTP " + std::to_string(http) +
                                " for range " + std::to_string(start) + "-" +
                                std::to_string(end));
                        }
                        return failTerminal("HTTP " + std::to_string(http) + " for range " +
                                            std::to_string(start) + "-" + std::to_string(end));
                    }
                    // Refuse conflicting duplicate Content-Range headers (F097).
                    if (meta.conflictingContentRange) {
                        const std::string message = "conflicting Content-Range headers";
                        if (auxiliary) return auxPark(206, message);
                        return failTerminal(message);
                    }
                    // Any non-identity Content-Encoding header (even followed by
                    // "identity") means the bytes are encoded, never raw media (F099).
                    if (meta.nonIdentityEncodingSeen ||
                        !identityContentEncoding(meta.contentEncoding)) {
                        return failTerminal(
                            im->hasGrant
                                ? "STRICT_GRANT_ENCODING_MISMATCH: Content-Encoding is not "
                                  "identity"
                                : "unsupported Content-Encoding \"" +
                                      shortField(meta.contentEncoding.empty()
                                                     ? std::string("non-identity")
                                                     : meta.contentEncoding) +
                                      "\": is not identity");
                    }
                    // Validate the returned range against the request: a server
                    // that lies about offsets would silently corrupt playback.
                    const RangeInfo info = parseContentRange(meta.contentRange);
                    if (!info.ok) {
                        const std::string message =
                            "malformed Content-Range \"" + shortField(meta.contentRange) + "\"";
                        if (auxiliary) return auxPark(206, message);
                        return rangeFail(message);
                    }
                    if (im->strict) {
                        if (info.total < 0) {
                            return failTerminal(
                                im->hasGrant
                                    ? "STRICT_GRANT_LENGTH_MISMATCH: Content-Range total is "
                                      "unknown"
                                    : "strict range policy: Content-Range total is unknown");
                        }
                        if (!strongValidator(meta.etag)) {
                            return failTerminal(
                                im->hasGrant
                                    ? std::string("STRICT_GRANT_ETAG_MISMATCH: ") +
                                          (meta.etag.empty()
                                               ? std::string("ETag is missing")
                                               : "ETag is not a quoted strong validator")
                                    : "strict range policy: " +
                                          std::string(meta.etag.empty()
                                                          ? std::string("ETag is missing")
                                                          : "ETag is not a quoted strong validator"));
                        }
                        if (!identityContentEncoding(meta.contentEncoding)) {
                            return failTerminal(
                                im->hasGrant
                                    ? "STRICT_GRANT_ENCODING_MISMATCH: Content-Encoding is not "
                                      "identity"
                                    : "strict range policy: Content-Encoding \"" +
                                          shortField(meta.contentEncoding) + "\" is not identity");
                        }
                    }
                    if (im->hasGrant) {
                        if (info.total != im->grantLength) {
                            return failTerminal(
                                "STRICT_GRANT_LENGTH_MISMATCH: granted byte_length " +
                                std::to_string(im->grantLength) +
                                " != Content-Range total " + std::to_string(info.total));
                        }
                        if (meta.etag != im->grantEtag) {
                            // Never echo the raw pinned or observed validator;
                            // short SHA-256 digests + byte range distinguish
                            // replica drift from a missing/weak tag.
                            const std::string gotFp =
                                sha256Hex(meta.etag.data(), meta.etag.size()).substr(0, 8);
                            const std::string pinFp =
                                sha256Hex(im->grantEtag.data(), im->grantEtag.size()).substr(0, 8);
                            return failTerminal(
                                "STRICT_GRANT_ETAG_MISMATCH: observed validator (" + gotFp +
                                ") does not match the pinned grant validator (" + pinFp +
                                ") at " + std::to_string(start) + "-" + std::to_string(end));
                        }
                        if (!identityContentEncoding(meta.contentEncoding)) {
                            return failTerminal(
                                "STRICT_GRANT_ENCODING_MISMATCH: Content-Encoding is not identity");
                        }
                    }
                    if (info.start != start) {
                        const std::string message =
                            "Content-Range start " + std::to_string(info.start) +
                            " != requested " + std::to_string(start);
                        if (auxiliary) return auxPark(206, message);
                        return rangeFail(message);
                    }
                    if (info.end > end) {
                        const std::string message =
                            "Content-Range end " + std::to_string(info.end) +
                            " beyond requested window end " + std::to_string(end);
                        if (auxiliary) return auxPark(206, message);
                        return rangeFail(message);
                    }
                    if (info.total >= 0) {
                        if (info.end >= info.total) {
                            const std::string message =
                                "Content-Range end " + std::to_string(info.end) +
                                " past total " + std::to_string(info.total);
                            if (auxiliary) return auxPark(206, message);
                            return rangeFail(message);
                        }
                        if (im->size >= 0 && info.total != im->size) {
                            return rangeFail("resource total changed mid-stream (" +
                                             std::to_string(im->size) + " -> " +
                                             std::to_string(info.total) + ")");
                        }
                    }
                    // A server may only shorten the window at EOF, never arbitrarily.
                    const int64_t windowEnd =
                        (info.total >= 0 && end >= info.total) ? info.total - 1 : end;
                    if (info.end != windowEnd) {
                        const std::string message =
                            "Content-Range end " + std::to_string(info.end) +
                            " != requested window end " + std::to_string(windowEnd);
                        if (auxiliary) return auxPark(206, message);
                        return rangeFail(message);
                    }
                    const int64_t rangeLen = info.end - info.start + 1;
                    if ((int64_t)got.size() != rangeLen) {
                        const std::string message =
                            got.size() < (size_t)rangeLen
                                ? "truncated body: " + std::to_string(got.size()) + " of " +
                                      std::to_string(rangeLen) + " range bytes"
                                : "body larger than the validated Content-Range";
                        if (auxiliary) return auxPark(206, message);
                        if (got.size() < (size_t)rangeLen) {
                            transient = true;
                            hadTransient = true;
                            transientReason = message;
                            break;
                        }
                        return rangeFail(message);
                    }
                    if (meta.contentLength >= 0 && meta.contentLength != rangeLen) {
                        const std::string message =
                            "Content-Length " + std::to_string(meta.contentLength) +
                            " != Content-Range length " + std::to_string(rangeLen);
                        if (auxiliary) return auxPark(206, message);
                        return rangeFail(message);
                    }
                    // LOCATOR CONTINUITY, checked before any validator from this
                    // response is adopted: every window must resolve to the
                    // locator the first one did. A redirect may re-resolve the
                    // transfer inside one locator (a CDN hands out edges that
                    // way), but a different origin, path or content-selecting
                    // query is a different resource: it can carry any bytes at
                    // all — another episode, of the same length, with the same
                    // ETag string — and an entity tag is scoped to the resource
                    // that issued it, so a matching tag on another path proves
                    // nothing about the bytes already read from this one.
                    const std::string origin = urlOrigin(effective);
                    // Userinfo/query values may carry credentials: the diagnostic
                    // shows the same redacted form used for any other URI.
                    const auto show = [](const std::string& url) {
                        return shortField(media::redactUri(url));
                    };
                    if (im->strict && origin.empty()) {
                        return failTerminal("strict range policy: effective resource origin is missing");
                    }
                    if (im->hasGrant) {
                        const std::string key = urlContentKey(effective);
                        if (origin.empty() || key != im->grantContentKey ||
                            origin != im->grantOrigin ||
                            !RangeAvio::redirectHopAllowed(im->secure, effective)) {
                            return failTerminal(
                                "STRICT_GRANT_UNTRUSTED_REDIRECT: effective media resource does "
                                "not match the granted media URL");
                        }
                    }
                    if (!origin.empty()) {
                        // Transport policy again, after the transfer: the chain
                        // must never end on a scheme the locator did not
                        // authorize.
                        if (!RangeAvio::redirectHopAllowed(im->secure, effective)) {
                            return failTerminal("effective resource downgraded from https to " +
                                                show(origin));
                        }
                        const std::string key = urlContentKey(effective);
                        if (im->origin.empty()) {
                            im->origin = origin;
                            im->contentKey = key;
                        } else if (key != im->contentKey) {
                            // The selector can contain content identifiers; publish
                            // only a short digest of each side, never the query text
                            // itself.
                            return failTerminal(
                                "effective resource changed across requests: content selector " +
                                shortField(sha256Hex(im->contentKey.data(),
                                                     im->contentKey.size())) +
                                " -> " +
                                shortField(sha256Hex(key.data(), key.size())));
                        }
                    }
                    // REPRESENTATION VALIDATION: a changed validator means the
                    // bytes behind the same locator are different, so continuing
                    // would splice two resources. A validator that first appears
                    // says nothing about earlier windows, but once held it must
                    // stay present and equal: losing it drops the proof.
                    const auto checkValidator = [&](const std::string& observed,
                                                    std::string& held, const char* name) {
                        if (held.empty()) {
                            if (!observed.empty()) held = observed;
                            return true;
                        }
                        if (observed == held) return true;
                        im->lastError =
                            std::string("resource changed mid-stream: ") + name +
                            (observed.empty() ? " is missing from this response" : " changed");
                        return false;
                    };
                    if (!checkValidator(meta.etag, im->etag, "ETag")) {
                        return markTerminal(im->lastError);
                    }
                    // A late validator appearing after an unvalidated read cannot
                    // certify continuity with the earlier bytes (F004).
                    if (im->pinned && im->etag.empty() && !meta.etag.empty()) {
                        im->lastError =
                            "resource changed mid-stream: ETag appeared after unvalidated read";
                        return markTerminal(im->lastError);
                    }
                    // When a strong ETag is already pinned and matched this
                    // response, an absent Last-Modified from a cache hit is safe
                    // (F115); a *different* Last-Modified still fails.
                    const bool strongEtagMatched =
                        strongValidator(im->etag) && meta.etag == im->etag;
                    if (!(strongEtagMatched && meta.lastModified.empty())) {
                        if (!checkValidator(meta.lastModified, im->lastModified,
                                            "Last-Modified")) {
                            return markTerminal(im->lastError);
                        }
                    }

                    if (!auxiliary) {
                        im->ranged = true;
                        if (im->hasGrant) im->grantVerified = true;
                        if (info.total >= 0) im->size = info.total;
                        if (!im->pinned) {
                            im->pinned = true;
                            im->pinnedContentKey = im->contentKey;
                            im->pinnedSize = im->size;
                            im->pinnedIdentityEncoding =
                                identityContentEncoding(meta.contentEncoding);
                            im->pinnedStrength =
                                im->origin.empty()
                                    ? media::IdentityStrength::Unknown
                                    : strongValidator(im->etag)
                                          ? media::IdentityStrength::Verified
                                          : im->size >= 0 ? media::IdentityStrength::Uncertain
                                                          : media::IdentityStrength::Unknown;
                            if (im->pinnedStrength == media::IdentityStrength::Verified)
                                im->pinnedEtag = im->etag;
                        }
                        // Qualification windows: three consecutive clean
                        // sequential 206s in the current read epoch. The
                        // initial probe/open window never counts; retries and
                        // non-sequential reads reset the streak.
                        if (im->strict && countQualification) {
                            const bool clean = !hadTransient && attempts == 1 &&
                                               im->expectedSequentialStart == start;
                            if (clean) im->policy.noteCleanSequentialWindow();
                            else if (im->expectedSequentialStart < 0 ||
                                     start <= im->expectedSequentialStart)
                                im->policy.noteUncleanWindow();
                        }
                        if (im->expectedSequentialStart < 0 ||
                            start <= im->expectedSequentialStart)
                            im->expectedSequentialStart = info.end + 1;
                        // Throughput evidence: one sample per validated
                        // transfer, the average over the last kRollingWindows.
                        im->stats.bytesTransferred += (uint64_t)rangeLen;
                        im->stats.windows++;
                        im->stats.consecutiveFailures = 0;
                        im->rolling[im->rollingNext] = {
                            (uint64_t)rangeLen,
                            (uint64_t)std::max<int64_t>(0, elapsed)};
                        im->rollingNext = (im->rollingNext + 1) % kRollingWindows;
                        if (im->rollingCount < kRollingWindows) im->rollingCount++;
                        uint64_t rollingBytes = 0;
                        uint64_t rollingNs = 0;
                        for (size_t i = 0; i < im->rollingCount; ++i) {
                            rollingBytes += im->rolling[i].first;
                            rollingNs += im->rolling[i].second;
                        }
                        im->stats.rollingWindows = im->rollingCount;
                        im->stats.averageBytesPerSecond =
                            rollingNs == 0 ? 0.0
                                           : (double)rollingBytes * 1e9 / (double)rollingNs;
                        im->stats.windowBytes = kWindow;
                    } else {
                        im->stats.lane2Windows++;
                        im->stats.lane2BytesTransferred += (uint64_t)rangeLen;
                        im->lastAuxiliaryStatus = 206;
                    }
                    if (im->liveRenewal && im->renewal) {
                        ether::DirectPlayRangeValidation v;
                        v.ok = true;
                        v.requestedStart = start;
                        v.requestedEnd = end;
                        v.rangeStart = info.start;
                        v.rangeEnd = info.end;
                        v.totalLength = info.total;
                        v.strongEtag = meta.etag;
                        v.contentEncoding = meta.contentEncoding;
                        v.effectiveUrl = effective;
                        const auto decision = im->renewal->onRangeComplete(
                            liveAttempt, liveSeekEpoch, liveGeneration, start, end, v,
                            liveNowNs(im));
                        if (decision.action == ether::DirectPlayRenewalAction::StopFailure) {
                            setLiveTerminalLocked(im, decision.reasonCode, decision.detail);
                            error = im->lastError;
                            return AVERROR(EIO);
                        }
                        if (decision.action == ether::DirectPlayRenewalAction::StaleIgnored) {
                            error = "stale range completion discarded";
                            return AVERROR_EXIT;
                        }
                    }
                    body = std::move(got);
                    // lastError describes the most recent transfer: a later
                    // success clears it, so a stale failure cannot turn a genuine
                    // end of input into a fault.
                    if (!auxiliary) im->lastError.clear();
                    return 0;
            }
            if (transient) {
                if (auxiliary) return auxPark((int)http, transientReason);
                hadTransient = true;
                im->stats.transientFailures++;
                im->stats.consecutiveFailures++;
                im->stats.lastTransientStatus = http > 0 ? (int)http : 0;
                const int64_t shift = std::min(attempts - 1, 4);
                delayMs = std::min<int64_t>(kBackoffBaseMs << shift, kBackoffCapMs);
                const int64_t retryAfter = retryAfterMs(meta.retryAfter);
                if (retryAfter > delayMs) delayMs = retryAfter;
                if (delayMs > 60LL * 1000) delayMs = 60LL * 1000;
                const int64_t budgetLeft = retryDeadline - steadyNs();
                if (attempts >= kMaxAttempts || budgetLeft <= delayMs * 1000 * 1000LL) {
                    // A 400 on a later window of a stream that was accepted
                    // means the origin stopped honouring this link, which on the
                    // measured CDN is what expiry looks like. Say what it means
                    // to the viewer instead of only naming the range.
                    const std::string hint =
                        (http == 400 || http == 401 || http == 403)
                            ? "; the link may have expired - reopen it from its source"
                            : std::string();
                    return failTerminal("range " + std::to_string(start) + "-" +
                                        std::to_string(end) + " failed after " +
                                        std::to_string(attempts) + " attempts: " +
                                        transientReason + hint);
                }
            }
        }
        if (!transient) return AVERROR(EIO);
        if (auxiliary) return kAuxiliaryParked;
        // Backoff wait: interrupted promptly by the attempt's stop token, by an
        // abort (a seek superseding this window) or by close(). The wait is
        // sliced so a stop request wakes even when nothing notifies the cv.
        {
            std::unique_lock<std::mutex> lk(im->m);
            // Retry-After and retry backoff never extend the one monotonic
            // refill deadline: a live refill clamps the wait to the deadline
            // and re-checks it on every slice.
            int64_t boundedDelayMs = delayMs;
            if (im->liveRenewal && im->renewal && im->control &&
                im->control->refillActive()) {
                const int64_t remaining =
                    im->control->refillDeadlineNs() - liveNowNs(im);
                if (remaining <= 0) {
                    if (!syncRefillDeadlineLocked(im, liveNowNs(im))) {
                        error = im->lastError;
                        return AVERROR(EIO);
                    }
                } else {
                    const int64_t remainingMs = (remaining + 999999) / 1000000;
                    if (boundedDelayMs > remainingMs) boundedDelayMs = remainingMs;
                }
            }
            const auto deadline =
                std::chrono::steady_clock::now() + std::chrono::milliseconds(boundedDelayMs);
            const auto interrupted = [&] {
                return im->stop.stop_requested() || abortFlag->load() ||
                       im->shutdown || token != im->windowToken ||
                       (auxiliary && jobEpoch != im->readEpoch);
            };
            while (!interrupted()) {
                if (im->liveRenewal && im->renewal && im->control &&
                    im->control->refillActive()) {
                    if (!syncRefillDeadlineLocked(im, liveNowNs(im))) {
                        error = im->lastError;
                        return AVERROR(EIO);
                    }
                }
                const auto now = std::chrono::steady_clock::now();
                if (now >= deadline) break;
                const auto slice =
                    std::min(deadline, now + std::chrono::milliseconds(10));
                im->cv.wait_until(lk, slice);
            }
            if (interrupted()) {
                if (im->stop.stop_requested()) {
                    im->cancelled = true;
                    im->lastError = "cancelled";
                    error = im->lastError;
                } else if (token == im->windowToken) {
                    im->lastError = "cancelled";
                    error = im->lastError;
                }
                return AVERROR_EXIT;
            }
            im->stats.retries++;
        }
    }
}

// Probe a rotated candidate grant URL with a real bounded range GET at the
// current first missing byte before any rotation is published. Validates the
// complete strict expectation set (single-part 206, exact Content-Range/body,
// positive total, pinned strong ETag, identity encoding, trusted origin). The
// probe never mutates committed continuity state; failures return a typed
// reason code and no URL/validator text.
static ether::DirectPlayRangeValidation probeCandidate(
    RangeImpl* im, const RangeAvio::GrantExpectations& candidate, int64_t offset,
    std::stop_token stop) {
    ether::DirectPlayRangeValidation v;
    v.requestedStart = offset;
    v.strongEtag.clear();
    const auto fail = [&](const char* reason) {
        v.ok = false;
        v.reasonCode = reason;
        return v;
    };
    if (offset < 0 || candidate.byteLength <= 0 || offset >= candidate.byteLength)
        return fail("STRICT_GRANT_RANGE_REFUSED");
    if (!strongValidator(candidate.strongEtag))
        return fail("STRICT_GRANT_ETAG_MISMATCH");
    if (candidate.contentEncoding != "identity")
        return fail("STRICT_GRANT_ENCODING_MISMATCH");
    int64_t end = 0;
    if (!addChecked(offset, kWindow - 1, end)) return fail("STRICT_GRANT_RANGE_REFUSED");
    if (end >= candidate.byteLength) end = candidate.byteLength - 1;
    if (end < offset) return fail("STRICT_GRANT_RANGE_REFUSED");
    v.requestedEnd = end;

    TransferControl control{stop, &im->probeAbort};
    std::vector<uint8_t> got;
    long http = 0;
    ResponseMeta meta;
    std::string detail;
    std::string effective;
    const int64_t now = liveNowNs(im);
    int64_t timeoutMs = 10000;
    if (im->control && im->control->refillActive()) {
        const int64_t rem = im->control->refillDeadlineNs() - now;
        if (rem <= 0) return fail("REFILL_TIMEOUT");
        timeoutMs = std::min<int64_t>(timeoutMs, (rem + 999999) / 1000000);
    }
    FetchOptions fetchOpts;
    fetchOpts.strict = true;
    fetchOpts.ranged = true;
    fetchOpts.hasGrant = im->hasGrant;
    fetchOpts.secure = RangeAvio::secureLocator(candidate.mediaUrl);
    fetchOpts.pinnedEtag = candidate.strongEtag;
    fetchOpts.hasIfMatchOverride = true;
    fetchOpts.ifMatchOverride = candidate.strongEtag;
    const FetchOutcome outcome =
        fetch(im->easy, fetchOpts, candidate.mediaUrl, offset, end, got, http, meta, detail,
              effective, control, timeoutMs);
    if (control.stop.stop_requested()) return fail("CANCELLED");
    if (outcome == FetchOutcome::Cancelled) {
        return fail(im->probeAbort.load() ? "PROBE_SUPERSEDED" : "CANCELLED");
    }
    if (http == 412) return fail("STRICT_GRANT_HTTP_412");
    if (http == 401 || http == 403) return fail("STRICT_GRANT_MEDIA_AUTH_REFUSED");
    if (outcome == FetchOutcome::Refused || outcome == FetchOutcome::Overflow)
        return fail("STRICT_GRANT_RANGE_REFUSED");
    if (outcome == FetchOutcome::TerminalTransport) {
        if (detail.find("redirect") != std::string::npos ||
            detail.find("downgrade") != std::string::npos)
            return fail("STRICT_GRANT_UNTRUSTED_REDIRECT");
        return fail("STRICT_GRANT_RANGE_REFUSED");
    }
    if (outcome == FetchOutcome::TransientTransport) return fail("PROVIDER_UNAVAILABLE");
    if (http != 206) return fail("STRICT_GRANT_RANGE_REFUSED");
    const RangeInfo info = parseContentRange(meta.contentRange);
    if (!info.ok || info.start != offset || info.end != end)
        return fail("STRICT_GRANT_RANGE_REFUSED");
    if (info.total < 0 || info.total != candidate.byteLength)
        return fail("STRICT_GRANT_LENGTH_MISMATCH");
    if (!strongValidator(meta.etag) || meta.etag != candidate.strongEtag)
        return fail("STRICT_GRANT_ETAG_MISMATCH");
    if (!identityContentEncoding(meta.contentEncoding))
        return fail("STRICT_GRANT_ENCODING_MISMATCH");
    const int64_t rangeLen = info.end - info.start + 1;
    if ((int64_t)got.size() != rangeLen)
        return fail("STRICT_GRANT_RANGE_REFUSED");
    if (meta.contentLength >= 0 && meta.contentLength != rangeLen)
        return fail("STRICT_GRANT_RANGE_REFUSED");
    const std::string origin = urlOrigin(effective);
    const std::string key = urlContentKey(effective);
    const std::string expectedOrigin = urlOrigin(candidate.mediaUrl);
    const std::string expectedKey = urlContentKey(candidate.mediaUrl);
    if (origin.empty() || key.empty() || expectedOrigin.empty() || expectedKey.empty() ||
        origin != expectedOrigin || key != expectedKey ||
        !RangeAvio::redirectHopAllowed(RangeAvio::secureLocator(candidate.mediaUrl), effective))
        return fail("STRICT_GRANT_UNTRUSTED_REDIRECT");
    v.ok = true;
    v.rangeStart = info.start;
    v.rangeEnd = info.end;
    v.totalLength = info.total;
    v.strongEtag = meta.etag;
    v.contentEncoding = meta.contentEncoding;
    v.effectiveUrl = effective;
    return v;
}

static void cancelAuxLocked(RangeImpl* im);

// Service one active renewal operation on the owning prefetch thread until it
// rotates, fails terminally or is cancelled. A seek during renewal keeps the
// same operation and re-runs the real probe for the new first missing byte.
static int driveLiveRenewal(RangeImpl* im, std::stop_token stop) {
    for (;;) {
        if (stop.stop_requested()) return -2;
        int64_t now = liveNowNs(im);
        RangeAvio::GrantExpectations probeExp;
        int64_t probeOffset = 0;
        int64_t probeSeekEpoch = 0;
        uint64_t oldGen = 0;
        bool doProbe = false;
        {
            std::lock_guard<std::mutex> lk(im->m);
            if (im->shutdown) return -2;
            if (im->grantTerminal) return -1;
            if (!im->renewal || !im->renewal->renewalInFlight()) return 0;
            if (!syncRefillDeadlineLocked(im, now)) return -1;
            RangeAvio::DirectPlayRenewalEvent ev;
            bool haveEvent = false;
            if (im->control && im->control->takeEvent(ev)) haveEvent = true;
            if (haveEvent) {
                if (ev.attempt != 0 && ev.attempt != im->renewalAttempt) continue;
                const uint64_t attempt = ev.attempt == 0 ? im->renewalAttempt : ev.attempt;
                if (ev.kind == RangeAvio::DirectPlayRenewalEvent::Kind::Failure) {
                    const auto d = im->renewal->onRenewalResponse(
                        attempt, ev.oldGrantGeneration, nullptr, ev.reasonCode, ev.detail, now);
                    if (d.action == ether::DirectPlayRenewalAction::StopFailure) {
                        setLiveTerminalLocked(im, d.reasonCode, d.detail);
                        return -1;
                    }
                } else {
                    RangeAvio::GrantExpectations cand = ev.candidate;
                    if (!cand.clockNs) cand.clockNs = im->activeExpectations.clockNs;
                    if (!cand.control) cand.control = im->control;
                    if (cand.attempt == 0) cand.attempt = im->renewalAttempt;
                    if (cand.grantGeneration == 0)
                        cand.grantGeneration = ev.oldGrantGeneration + 1;
                    const ether::DirectPlayGrant g = grantFromExpectations(cand);
                    const auto d = im->renewal->onRenewalResponse(
                        attempt, ev.oldGrantGeneration, &g, {}, {}, now);
                    if (d.action == ether::DirectPlayRenewalAction::StopFailure) {
                        setLiveTerminalLocked(im, d.reasonCode, d.detail);
                        return -1;
                    }
                    if (d.action == ether::DirectPlayRenewalAction::ProbeNewUrl) {
                        cand.grantGeneration = d.newGrantGeneration;
                        im->pendingCandidate = std::move(cand);
                        im->probeAttempted = false;
                    }
                }
                continue;
            }
            if (im->renewal->pendingCandidate() != nullptr && im->pendingCandidate.has_value()) {
                const int64_t curSeek = im->renewal->seekEpoch();
                const int64_t curOffset = im->renewal->firstMissingByte();
                if (!im->probeAttempted || im->lastProbeSeekEpoch != curSeek ||
                    im->lastProbeOffset != curOffset) {
                    probeExp = *im->pendingCandidate;
                    probeOffset = curOffset;
                    probeSeekEpoch = curSeek;
                    oldGen = static_cast<uint64_t>(im->renewal->renewalOldGeneration());
                    im->probeAttempted = true;
                    im->lastProbeSeekEpoch = curSeek;
                    im->lastProbeOffset = curOffset;
                    im->probeAbort.store(false);
                    doProbe = true;
                }
            }
        }
        if (!doProbe) {
            if (im->control) im->control->waitForEvent(5);
            else {
                std::unique_lock<std::mutex> lk(im->m);
                im->cv.wait_for(lk, std::chrono::milliseconds(5));
            }
            continue;
        }
        const ether::DirectPlayRangeValidation v = probeCandidate(im, probeExp, probeOffset, stop);
        now = liveNowNs(im);
        {
            std::lock_guard<std::mutex> lk(im->m);
            if (im->shutdown) return -2;
            if (im->grantTerminal) return -1;
            const auto d = im->renewal->onProbeResult(im->renewalAttempt, oldGen, probeSeekEpoch,
                                                      probeOffset, v, now);
            if (d.action == ether::DirectPlayRenewalAction::StopFailure) {
                setLiveTerminalLocked(im, d.reasonCode, d.detail);
                return -1;
            }
            if (d.action == ether::DirectPlayRenewalAction::RotateAndRestart) {
                RangeAvio::GrantExpectations cand = probeExp;
                cand.grantGeneration = d.newGrantGeneration;
                im->url = cand.mediaUrl;
                im->grantMediaUrl = cand.mediaUrl;
                im->grantOrigin = urlOrigin(cand.mediaUrl);
                im->grantContentKey = urlContentKey(cand.mediaUrl);
                im->grantEtag = cand.strongEtag;
                im->grantLength = cand.byteLength;
                im->grantEncoding = cand.contentEncoding;
                im->secure = RangeAvio::secureLocator(cand.mediaUrl);
                const std::string effective =
                    v.effectiveUrl.empty() ? cand.mediaUrl : v.effectiveUrl;
                im->origin = urlOrigin(effective);
                im->contentKey = urlContentKey(effective);
                im->etag = cand.strongEtag;
                im->lastModified.clear();
                im->activeExpectations = cand;
                if (!im->activeExpectations.control)
                    im->activeExpectations.control = im->control;
                im->size = cand.byteLength;
                if (im->pinned) {
                    im->pinnedContentKey = im->contentKey;
                    im->pinnedSize = im->size;
                    im->pinnedEtag = cand.strongEtag;
                }
                // Atomic rotation: preserve only committed/validated window
                // bytes; discard uncommitted old-generation read-ahead across
                // both lanes. Locked attempts stay locked (v1: token rotation
                // never reopens a comparable sample failure).
                im->ready = false;
                im->readyBody.clear();
                im->readyError = 0;
                im->readyDetail.clear();
                cancelAuxLocked(im);
                im->policy.onTokenRotation();
                im->expectedSequentialStart = im->renewal->firstMissingByte();
                im->policyLastNowNs = 0;
                im->policyPrevEligible = false;
                im->policyIntervalMinRunway = 0;
                im->grantFailure.clear();
                im->grantTerminal = false;
                im->transportTerminal = false;
                im->transportTerminalError.clear();
                im->expirySignal = false;
                im->probeAttempted = false;
                im->pendingCandidate.reset();
                configureExpiryFromExpectations(im, cand, now);
                publishLiveStatusLocked(im, false);
                im->cv.notify_all();
                return 0;
            }
            if (d.action == ether::DirectPlayRenewalAction::ProbeNewUrl) {
                // A seek superseded the probe: keep the same renewal operation
                // and re-probe at the current first missing byte.
                im->probeAttempted = false;
            }
        }
    }
}

// ---- Adaptive two-lane helpers (all called with im->m held unless noted) ----

static RangeAvio::PlaybackTransportControl::Activity currentActivity(RangeImpl* im) {
    if (im->transportConfig.control) return im->transportConfig.control->activity();
    RangeAvio::PlaybackTransportControl::Activity a;
    a.readDemandActive = true;
    return a;
}

static uint64_t cacheUsedLocked(RangeImpl* im, uint64_t externalRetainedBytes) {
    uint64_t used = im->window.size();
    // The single-lane ready successor, in-flight single reservation and
    // parallel ahead queue hold bytes in the same RAM ceiling; count every
    // retained/reserved slot once.
    if (!im->parallelQueue && im->inFlight) {
        const uint64_t reserve =
            im->size >= 0 && im->wantStart >= 0
                ? static_cast<uint64_t>(
                      std::max<int64_t>(0, std::min<int64_t>(kWindow, im->size - im->wantStart)))
                : static_cast<uint64_t>(kWindow);
        used += reserve;
    }
    if (im->ready && im->readyError == 0) used += im->readyBody.size();
    for (const auto& q : im->ahead) used += q.body.size();
    for (const auto& p : im->pendingWindows) used += p.second.size();
    for (const auto& r : im->reservedRanges) {
        if (r.second.end >= r.second.start)
            used += static_cast<uint64_t>(r.second.end - r.second.start + 1);
    }
    used += externalRetainedBytes;
    return used;
}

// Common union of verified contiguous intervals: current window, ready
// single-lane successor, parallel ahead queue, and (when requested) validated
// out-of-order pending windows. Adjacent validated buffers merge; a hole stops
// the span at the current read position. Ready bytes were previously omitted,
// which made a healthy single-lane reader look one window shorter.
static int64_t verifiedContiguousEndLocked(RangeImpl* im, bool includePending) {
    std::vector<std::pair<int64_t, int64_t>> spans;
    auto add = [&spans](int64_t start, int64_t size) {
        if (size > 0) spans.emplace_back(start, start + size);
    };
    add(im->windowPos, static_cast<int64_t>(im->window.size()));
    if (im->ready && im->readyError == 0 && im->readyStart >= 0)
        add(im->readyStart, static_cast<int64_t>(im->readyBody.size()));
    for (const auto& q : im->ahead)
        add(q.start, static_cast<int64_t>(q.body.size()));
    if (includePending) {
        for (const auto& p : im->pendingWindows)
            add(p.first, static_cast<int64_t>(p.second.size()));
    }
    if (spans.empty()) return im->pos;
    std::sort(spans.begin(), spans.end());
    std::vector<std::pair<int64_t, int64_t>> merged;
    merged.reserve(spans.size());
    for (const auto& span : spans) {
        if (span.second <= span.first) continue;
        if (!merged.empty() && span.first <= merged.back().second)
            merged.back().second = std::max(merged.back().second, span.second);
        else
            merged.push_back(span);
    }
    int64_t cursor = im->pos;
    for (const auto& span : merged) {
        if (span.second <= cursor) continue;
        if (span.first > cursor) break;
        cursor = std::max(cursor, span.second);
    }
    if (im->size >= 0 && cursor > im->size) cursor = im->size;
    if (cursor < im->pos) cursor = im->pos;
    return cursor;
}

static int64_t contiguousEndLocked(RangeImpl* im) {
    return verifiedContiguousEndLocked(im, false);
}

static int64_t runwayLocked(RangeImpl* im) {
    const int64_t end = verifiedContiguousEndLocked(im, true);
    if (im->size >= 0 && end > im->size) return std::max<int64_t>(0, im->size - im->pos);
    return end > im->pos ? end - im->pos : 0;
}

static int64_t earliestUncoveredLocked(RangeImpl* im) {
    int64_t cursor = contiguousEndLocked(im);
    for (;;) {
        auto pit = im->pendingWindows.find(cursor);
        if (pit != im->pendingWindows.end()) {
            cursor += static_cast<int64_t>(pit->second.size());
            continue;
        }
        bool advanced = false;
        for (const auto& entry : im->reservedRanges) {
            const RangeImpl::ReservedRange& r = entry.second;
            if (r.start == cursor) {
                cursor = r.end + 1;
                advanced = true;
                break;
            }
            if (r.start > cursor) break;
        }
        if (!advanced) return cursor;
    }
}

static void drainPendingLocked(RangeImpl* im) {
    bool changed = false;
    for (;;) {
        const int64_t end = contiguousEndLocked(im);
        auto it = im->pendingWindows.find(end);
        if (it == im->pendingWindows.end()) break;
        RangeImpl::QueuedWindow w;
        w.start = end;
        w.body = std::move(it->second);
        im->pendingWindows.erase(it);
        const uint64_t len = static_cast<uint64_t>(w.body.size());
        im->ahead.push_back(std::move(w));
        im->contiguousValidatedBytes += len;
        if (im->liveRenewal && im->renewal)
            im->renewal->advanceFirstMissingByte(end + static_cast<int64_t>(len));
        changed = true;
    }
    if (changed) im->cv.notify_all();
}

static void refreshPolicyStatsLocked(RangeImpl* im,
                                     uint64_t externalRetainedBytes = 0) {
    const AdaptiveTransportPolicy::Snapshot snap = im->policy.snapshot();
    im->stats.transportMode = transportModeName(snap.mode);
    im->stats.lane2State = snap.laneState;
    im->stats.parallelReadActive = snap.parallelReadActive;
    im->stats.parallelReadLabel = snap.parallelReadLabel;
    im->stats.observedBytesPerSecond = snap.observedBytesPerSecond;
    im->stats.singleLaneSampleBytesPerSecond = snap.singleLaneSampleBytesPerSecond;
    im->stats.dualLaneSampleBytesPerSecond = snap.dualLaneSampleBytesPerSecond;
    im->stats.singleLaneSamples = snap.singleLaneSamples;
    im->stats.dualLaneSamples = snap.dualLaneSamples;
    im->stats.cleanSequentialWindows = snap.cleanSequentialWindows;
    im->stats.lane2Opens = snap.lane2Opens;
    im->stats.lane2Keeps = snap.lane2Keeps;
    im->stats.lane2Locks = snap.lane2Locks;
    im->stats.lane2Parks = snap.lane2Parks;
    im->stats.lastLane2Reason = snap.lastReason;
    im->stats.lastSampleResult = snap.lastSampleResult;
    im->stats.cacheUsedBytes = cacheUsedLocked(im, externalRetainedBytes);
    im->stats.cacheCeilingBytes =
        static_cast<uint64_t>(im->policy.cacheCeilingBytes() > 0
                                  ? im->policy.cacheCeilingBytes()
                                  : kAdaptiveSharedCacheCeilingBytes);
    im->stats.lastAuxiliaryStatus = im->lastAuxiliaryStatus;
    im->stats.contiguousValidatedBytes = im->contiguousValidatedBytes;
    im->stats.runwayBytes = runwayLocked(im);
    im->stats.totalBytes = im->size;
    im->stats.httpCode = im->httpCode;
    im->stats.pos = im->pos;
    im->stats.windowPos = im->windowPos;
    im->stats.wantStart = im->wantStart;
    im->stats.readyStart = im->readyStart;
    im->stats.inFlight = im->inFlight;
    im->stats.ready = im->ready;
    im->stats.grantTerminal = im->grantTerminal;
    im->stats.transportTerminal = im->transportTerminal;
    im->stats.renewalInFlight = im->renewal && im->renewal->renewalInFlight();
    im->stats.lastError = im->lastError;
}

// The parallel scheduler's bounded lookahead counts already-validated ahead
// windows, validated out-of-order completions and in-flight reservations. The
// single-lane ready successor will become one ahead window on transition.
static int effectiveLookaheadWindows(const RangeImpl* im) {
    return (im && im->transportConfig.lookaheadWindows >= 2)
               ? im->transportConfig.lookaheadWindows
               : 4;
}

static int lookaheadWindowsLocked(RangeImpl* im) {
    int count = static_cast<int>(im->ahead.size() + im->pendingWindows.size() +
                                 im->reservedRanges.size());
    if (!im->parallelQueue && im->ready && im->readyError == 0) ++count;
    return count;
}

static bool primaryFetchLiveLocked(RangeImpl* im) {
    if (!im->parallelQueue)
        return (im->inFlight || (im->wantStart >= 0 && !im->inFlight)) && !im->ready;
    for (const auto& entry : im->reservedRanges) {
        if (!entry.second.auxiliary) return true;
    }
    return false;
}

static bool auxiliaryFetchLiveLocked(RangeImpl* im) {
    if (im->auxInFlight || im->auxJobReady) return true;
    for (const auto& entry : im->reservedRanges) {
        if (entry.second.auxiliary) return true;
    }
    return false;
}

// Feed the policy only real active demand time and contiguous validated bytes.
// Wall time qualifies only while there is genuine schedulable demand and
// reservation headroom at both widths:
//  - single width: an actual fetch is in flight (not idle waiting on an
//    already-filled ready successor),
//  - dual width: both lane reservations fit inside the shared RAM ceiling and
//    the bounded four-window lookahead (while parallel, both lanes are live
//    instead of stalled on a full lookahead).
// Paused/seeking/near-EOF/renewal/cache-full intervals are never counted; an
// ineligible interval closes the partial sample without recording win/loss.
static void adaptiveTickLocked(RangeImpl* im, int64_t now) {
    const auto act = currentActivity(im);
    const bool nearEof =
        act.nearEof || (im->size >= 0 && im->pos >= 0 &&
                        im->size - im->pos <= 2LL * kWindow);
    const bool renewing =
        im->liveRenewal && im->renewal && im->renewal->renewalInFlight();
    const uint64_t used = cacheUsedLocked(im, act.externalRetainedBytes);
    const uint64_t ceiling = static_cast<uint64_t>(
        im->policy.cacheCeilingBytes() > 0 ? im->policy.cacheCeilingBytes()
                                           : kAdaptiveSharedCacheCeilingBytes);
    const int lookahead = lookaheadWindowsLocked(im);
    const bool cacheOver = used >= ceiling;
    const bool primaryLive = primaryFetchLiveLocked(im);
    const bool auxLive = auxiliaryFetchLiveLocked(im);
    const bool workLive = im->parallelQueue ? (primaryLive || auxLive) : primaryLive;
    bool schedulableWork = false;
    if (!im->parallelQueue) {
        schedulableWork = primaryLive;
    } else if (workLive) {
        // Both/one lanes are already actively transferring under valid
        // reservations: that is genuine demand even when the bounded
        // four-window lookahead is full (the cap only stops launching more).
        schedulableWork = true;
    } else if (im->size < 0 || earliestUncoveredLocked(im) < im->size) {
        const int64_t target = earliestUncoveredLocked(im);
        const int64_t len = im->size >= 0
                                ? std::min<int64_t>(kWindow, im->size - target)
                                : kWindow;
        const int maxLookahead = effectiveLookaheadWindows(im);
        if (len > 0 && lookahead < maxLookahead &&
            (lookahead == 0 || used + static_cast<uint64_t>(len) <= ceiling))
            schedulableWork = true;
    }
    const bool singleSchedulable = schedulableWork;
    const bool wantsDualOpen =
        im->policy.state() == AdaptiveTransportPolicy::State::Parked ||
        im->policy.state() == AdaptiveTransportPolicy::State::Backoff;
    const int maxLookahead = effectiveLookaheadWindows(im);
    const bool dualHeadroom =
        im->parallelQueue
            ? (wantsDualOpen
                   ? (schedulableWork &&
                      lookahead < maxLookahead &&
                      im->policy.cacheRoomFor(used, 1))
                   : (workLive && used <= ceiling &&
                      lookahead <= maxLookahead))
            : (lookahead + 2 <= maxLookahead &&
               im->policy.cacheRoomFor(used, 2));
    const bool phaseAllowed = act.readDemandActive && !act.paused && !act.seeking &&
                              !nearEof && !renewing && !cacheOver;
    AdaptiveTransportPolicy::Context ctx;
    ctx.readDemandActive = act.readDemandActive;
    ctx.paused = act.paused;
    ctx.seeking = act.seeking;
    ctx.nearEof = nearEof;
    ctx.renewing = renewing;
    ctx.estimatedForwardDemandBytesPerSecond =
        act.estimatedForwardDemandBytesPerSecond > 0.0
            ? act.estimatedForwardDemandBytesPerSecond
            : im->transportConfig.estimatedForwardDemandBytesPerSecond;
    ctx.lowWaterBytes = im->transportConfig.lowWaterBytes;
    ctx.cacheUsedBytes = used;
    ctx.windowBytes = static_cast<uint64_t>(kWindow);
    ctx.cacheFull = cacheOver;
    ctx.singleWidthSchedulable = singleSchedulable;
    ctx.dualWidthHeadroom = dualHeadroom;
    ctx.lookaheadDepthWindows = maxLookahead;
    ctx.runwayBytes = runwayLocked(im);

    if (im->policyLastNowNs == 0) {
        im->policyLastNowNs = now;
        im->policyPrevEligible = false;
        im->policyIntervalMinRunway = ctx.runwayBytes;
        im->policyLastContiguousBytes = im->contiguousValidatedBytes;
        im->policyLastWaitNs = im->firstHoleWaitNs;
        im->policyLastRebuffers = act.rebufferCount;
    }
    int64_t dt = now - im->policyLastNowNs;
    if (dt < 0) dt = 0;
    const bool eligibleNow = phaseAllowed && singleSchedulable && dualHeadroom;
    if (dt > 0) {
        // A seek/renewal resets policyLastNowNs to 0 above, so dt never spans a
        // reset. If the phase became ineligible mid-interval (pause/seek/EOF),
        // discard that interval and close the partial rather than attributing
        // it to active transport time.
        if (im->policyPrevEligible && phaseAllowed) {
            AdaptiveTransportPolicy::Context observation = ctx;
            // The interval was eligible at its start and stayed eligible; use
            // the interval's lowest observed runway for a genuine fall check.
            observation.singleWidthSchedulable = true;
            observation.dualWidthHeadroom = true;
            observation.runwayBytes =
                std::min(im->policyIntervalMinRunway, ctx.runwayBytes);
            im->policy.setContext(observation);
            const uint64_t bytes =
                im->contiguousValidatedBytes >= im->policyLastContiguousBytes
                    ? im->contiguousValidatedBytes - im->policyLastContiguousBytes
                    : 0;
            const int64_t waitNs =
                im->firstHoleWaitNs >= im->policyLastWaitNs
                    ? static_cast<int64_t>(im->firstHoleWaitNs - im->policyLastWaitNs)
                    : 0;
            const uint64_t reb =
                act.rebufferCount >= im->policyLastRebuffers
                    ? act.rebufferCount - im->policyLastRebuffers
                    : 0;
            im->policy.observeActiveSlice(dt, bytes, waitNs, reb, now);
            im->policy.setContext(ctx);
        } else if (!phaseAllowed) {
            // Pause/seek/near-EOF/renewal/cache-full interrupts the partial
            // slice and any runway trend; it never bridges into later demand.
            im->policy.setContext(ctx);
            im->policy.onSampleInterrupted(now);
        } else {
            im->policy.setContext(ctx);
        }
        im->policyLastNowNs = now;
        im->policyLastContiguousBytes = im->contiguousValidatedBytes;
        im->policyLastWaitNs = im->firstHoleWaitNs;
        im->policyLastRebuffers = act.rebufferCount;
    } else {
        im->policy.setContext(ctx);
    }
    im->policyPrevEligible = eligibleNow;
    im->policyIntervalMinRunway = ctx.runwayBytes;
    refreshPolicyStatsLocked(im, act.externalRetainedBytes);
}

// Cancel/fence the auxiliary lane and discard out-of-order bytes when the
// policy leaves Parallel (or on seek/renewal/park/lock). The current window and
// already-contiguous validated bytes stay.
static void cancelAuxLocked(RangeImpl* im) {
    if (im->auxRequest.abort) im->auxRequest.abort->store(true);
    im->auxActiveJobId = 0;
    im->auxRequest.valid = false;
    im->auxJobReady = false;
    for (auto it = im->reservedRanges.begin(); it != im->reservedRanges.end();) {
        if (it->second.auxiliary) it = im->reservedRanges.erase(it);
        else ++it;
    }
    im->pendingWindows.clear();
    im->cv.notify_all();
}

static void enforcePolicyStateLocked(RangeImpl* im) {
    if (im->policy.state() != AdaptiveTransportPolicy::State::Parallel) {
        const bool hadAux = im->auxInFlight || im->auxRequest.valid || im->auxJobReady;
        if (hadAux || !im->pendingWindows.empty()) cancelAuxLocked(im);
    }
}

static void lane2Main(RangeImpl* im);

static bool enterParallelLocked(RangeImpl* im, int64_t now) {
    if (im->parallelQueue) return true;
    if (!im->policy.lane2Active()) return false;
    int64_t end = im->pos;
    if (!im->window.empty() && im->pos >= im->windowPos &&
        im->pos <= im->windowPos + static_cast<int64_t>(im->window.size()))
        end = im->windowPos + static_cast<int64_t>(im->window.size());
    if (im->ready && im->readyError == 0 && im->readyStart == end) {
        RangeImpl::QueuedWindow q;
        q.start = im->readyStart;
        q.body = std::move(im->readyBody);
        im->ahead.push_back(std::move(q));
    }
    im->ready = false;
    im->readyStart = -1;
    im->readyBody.clear();
    im->readyError = 0;
    im->readyDetail.clear();
    im->wantStart = -1;
    im->inFlight = false;
    im->parallelQueue = true;
    if (!im->lane2ThreadStarted) {
        im->lane2ThreadStarted = true;
        im->lane2Stop = false;
        im->lane2Thread = std::thread([im] { lane2Main(im); });
    }
    im->policyLastNowNs = now;
    im->policyPrevEligible = false;
    im->policyIntervalMinRunway = runwayLocked(im);
    im->policyLastContiguousBytes = im->contiguousValidatedBytes;
    im->policyLastWaitNs = im->firstHoleWaitNs;
    im->policyLastRebuffers = currentActivity(im).rebufferCount;
    im->cv.notify_all();
    return true;
}

static void lane2Main(RangeImpl* im) {
    for (;;) {
        RangeImpl::AuxJob job;
        {
            std::unique_lock<std::mutex> lk(im->m);
            im->cv.wait(lk, [&] {
                return im->shutdown || im->lane2Stop || im->auxJobReady;
            });
            if (im->shutdown || im->lane2Stop) break;
            if (!im->auxJobReady || !im->auxRequest.valid) {
                im->auxJobReady = false;
                continue;
            }
            job = im->auxRequest;
            im->auxJobReady = false;
            im->auxInFlight = true;
            im->auxActiveJobId = job.jobId;
            if (im->policy.autoEnabled() && im->policy.eligible())
                adaptiveTickLocked(im, liveNowNs(im));
        }
        std::vector<uint8_t> body;
        std::string error;
        int64_t retryAfter = 0;
        int auxStatus = 0;
        FetchSnapshot snap;
        snap.url = job.url;
        snap.secure = job.secure;
        snap.strict = job.strict;
        snap.ranged = job.ranged;
        snap.hasGrant = job.hasGrant;
        snap.pinnedEtag = job.pinnedEtag;
        snap.generation = job.generation;
        const int rc = fetchAndValidate(im, job.start, job.token, body, error,
                                        true /*countQualification*/, true /*auxiliary*/,
                                        job.epoch, &im->easy2,
                                        job.abort ? job.abort.get() : nullptr, &snap,
                                        &retryAfter, &auxStatus);
        {
            std::lock_guard<std::mutex> lk(im->m);
            const int64_t now = liveNowNs(im);
            const bool stillCurrent = im->auxActiveJobId == job.jobId;
            if (stillCurrent) im->auxActiveJobId = 0;
            for (auto it = im->reservedRanges.begin(); it != im->reservedRanges.end();) {
                if (it->second.auxiliary && it->second.jobId == job.jobId)
                    it = im->reservedRanges.erase(it);
                else
                    ++it;
            }
            im->auxInFlight = false;
            const bool epochCurrent =
                job.token == im->windowToken && job.epoch == im->readEpoch;
            bool completedOk = false;
            if (stillCurrent && !im->shutdown && !im->grantTerminal &&
                !im->transportTerminal && epochCurrent && rc == 0) {
                im->pendingWindows[job.start] = std::move(body);
                drainPendingLocked(im);
                completedOk = true;
            }
            // Observe the live dual-lane interval before any failure parks the
            // policy; an incomparable/aborted interval is closed, not credited.
            if (im->policy.autoEnabled() && im->policy.eligible()) {
                adaptiveTickLocked(im, now);
                enforcePolicyStateLocked(im);
            }
            if (stillCurrent && !im->shutdown && !im->grantTerminal &&
                !im->transportTerminal && epochCurrent && !completedOk) {
                if (rc == kAuxiliaryParked) {
                    im->lastAuxiliaryStatus = auxStatus;
                    im->policy.onAuxiliaryFailure(auxStatus == 429 || retryAfter > 0,
                                                  retryAfter, now);
                    enforcePolicyStateLocked(im);
                } else if (rc == kRenewalDeferred) {
                    im->expirySignal = true;
                } else if (rc == AVERROR_EXIT) {
                    // Fenced/stale completion: discard silently.
                } else {
                    // Terminal identity/412/auth/host failure: fetchAndValidate
                    // already recorded the typed reason and stopped the reader.
                }
            }
            refreshPolicyStatsLocked(im, currentActivity(im).externalRetainedBytes);
            im->cv.notify_all();
        }
    }
}

// Starts a due renewal request once (single-flight) and then drives it to
// rotation/failure. Returns 0 continue, -1 terminal failure, -2 cancelled.
static int serviceLiveRenewal(RangeImpl* im, std::stop_token stop) {
    if (!im->liveRenewal || !im->renewal) return 0;
    bool shouldDrive = false;
    bool needRequest = false;
    uint64_t oldGen = 0;
    {
        std::lock_guard<std::mutex> lk(im->m);
        if (im->shutdown || stop.stop_requested()) return -2;
        if (im->grantTerminal) return -1;
        const int64_t now = liveNowNs(im);
        if (!syncRefillDeadlineLocked(im, now)) return -1;
        if (im->renewal->renewalInFlight()) {
            shouldDrive = true;
        } else if (renewalDueLocked(im, now)) {
            // The probe offset is the first byte not present in committed/
            // validated buffered bytes: any uncommitted read-ahead window is
            // discarded, never counted as committed.
            const int64_t committedEnd =
                !im->window.empty() ? im->windowPos + (int64_t)im->window.size() : im->pos;
            if (im->renewal->firstMissingByte() != committedEnd)
                im->renewal->onSeek(committedEnd, now);
            const auto d = im->renewal->beginRenewal(im->renewalAttempt, now);
            if (d.action == ether::DirectPlayRenewalAction::StopFailure) {
                setLiveTerminalLocked(im, d.reasonCode, d.detail);
                return -1;
            }
            if (d.action == ether::DirectPlayRenewalAction::RequestRenewal) {
                oldGen = d.oldGrantGeneration;
                needRequest = !d.alreadyInFlight;
                // Discard uncommitted old-generation read-ahead bytes at once;
                // only previously validated committed window bytes survive.
                // Both lanes are fenced; the old generation cannot publish
                // anything after this point.
                im->ready = false;
                im->readyBody.clear();
                im->readyError = 0;
                im->readyDetail.clear();
                cancelAuxLocked(im);
                im->policy.beginRenewal();
                im->expectedSequentialStart = committedEnd;
                im->policyLastNowNs = 0;
                im->policyPrevEligible = false;
                im->policyIntervalMinRunway = 0;
                publishLiveStatusLocked(im, true);
                shouldDrive = true;
            }
        }
    }
    if (needRequest) {
        const bool requested =
            im->control && im->control->requestRenewal(im->renewalAttempt, oldGen);
        if (!requested) {
            std::lock_guard<std::mutex> lk(im->m);
            const int64_t now = liveNowNs(im);
            const auto d = im->renewal->onRenewalResponse(
                im->renewalAttempt, oldGen, nullptr, "DIRECT_PLAY_UNAVAILABLE",
                "live renewal path unavailable", now);
            if (d.action == ether::DirectPlayRenewalAction::StopFailure) {
                setLiveTerminalLocked(im, d.reasonCode, d.detail);
                return -1;
            }
        }
    }
    if (shouldDrive) return driveLiveRenewal(im, stop);
    return 0;
}

// One iteration of the parallel scheduler: at most two ranges in flight
// (primary lane + auxiliary lane), bounded lookahead and shared RAM cache
// accounting; contiguous validated bytes only are published in order.
static void parallelPrefetchStep(RangeImpl* im, std::stop_token stop) {
    const int kMaxLookaheadWindows = effectiveLookaheadWindows(im);
    int64_t pStart = -1, pEnd = -1;
    uint64_t pJobId = 0, pToken = 0, pEpoch = 0;
    bool launchAux = false;
    RangeImpl::AuxJob auxJob;
    {
        std::unique_lock<std::mutex> lk(im->m);
        auto hasWork = [&] {
            if (im->shutdown || stop.stop_requested() || im->grantTerminal ||
                im->transportTerminal)
                return true;
            if (im->liveRenewal && im->renewal &&
                (im->renewal->renewalInFlight() || renewalDueLocked(im, liveNowNs(im))))
                return true;
            if (im->size >= 0 && earliestUncoveredLocked(im) >= im->size) return false;
            const int lookahead = static_cast<int>(im->ahead.size() +
                                                   im->pendingWindows.size() +
                                                   im->reservedRanges.size());
            if (lookahead >= kMaxLookaheadWindows) return false;
            const auto act = currentActivity(im);
            const uint64_t used = cacheUsedLocked(im, act.externalRetainedBytes);
            const int64_t target = earliestUncoveredLocked(im);
            const int64_t len = (im->size >= 0)
                                    ? std::min<int64_t>(kWindow, im->size - target)
                                    : kWindow;
            if (len <= 0) return false;
            if (lookahead > 0 &&
                used + static_cast<uint64_t>(len) >
                    static_cast<uint64_t>(im->policy.cacheCeilingBytes()))
                return false;
            return true;
        };
        if (!hasWork()) {
            const auto deadline =
                std::chrono::steady_clock::now() + std::chrono::milliseconds(20);
            while (!hasWork()) {
                if (im->policy.autoEnabled() && im->policy.eligible() &&
                    !im->policy.locked()) {
                    if (im->cv.wait_until(lk, deadline) == std::cv_status::timeout) break;
                } else {
                    im->cv.wait(lk);
                }
            }
        }
        if (im->shutdown || stop.stop_requested() || im->grantTerminal ||
            im->transportTerminal)
            return;
        if (im->liveRenewal && im->renewal &&
            (im->renewal->renewalInFlight() || renewalDueLocked(im, liveNowNs(im))))
            return;
        int64_t now = liveNowNs(im);
        adaptiveTickLocked(im, now);
        enforcePolicyStateLocked(im);
        if ((im->policy.state() == AdaptiveTransportPolicy::State::Parked ||
             im->policy.state() == AdaptiveTransportPolicy::State::Backoff) &&
            im->policy.shouldOpenLane2(now)) {
            im->policy.onLane2Opened(now);
        }
        enforcePolicyStateLocked(im);
        const auto act = currentActivity(im);
        uint64_t used = cacheUsedLocked(im, act.externalRetainedBytes);
        const uint64_t ceiling =
            static_cast<uint64_t>(im->policy.cacheCeilingBytes());
        int lookahead = static_cast<int>(im->ahead.size() + im->pendingWindows.size() +
                                         im->reservedRanges.size());
        int64_t target = earliestUncoveredLocked(im);
        if (im->size < 0 || target < im->size) {
            int64_t end = 0;
            if (!addChecked(target, kWindow - 1, end)) {
                if (im->size >= 0) end = im->size - 1;
                else end = target;
            }
            if (im->size >= 0 && end >= im->size) end = im->size - 1;
            if (end >= target && lookahead < kMaxLookaheadWindows) {
                const int64_t len = end - target + 1;
                const bool roomPrimary =
                    used + static_cast<uint64_t>(len) <= ceiling || lookahead == 0;
                if (roomPrimary) {
                    bool wantAux = im->policy.lane2Active() && !im->auxInFlight &&
                                   !im->auxJobReady && im->pendingWindows.empty() &&
                                   im->reservedRanges.empty() && lookahead + 2 <= kMaxLookaheadWindows &&
                                   end == target + kWindow - 1 && end + 1 < im->size;
                    int64_t aStart = end + 1;
                    int64_t aEnd = aStart;
                    if (wantAux) {
                        aEnd = std::min<int64_t>(aStart + kWindow - 1, im->size - 1);
                        const uint64_t auxLen = static_cast<uint64_t>(aEnd - aStart + 1);
                        if (used + static_cast<uint64_t>(len) + auxLen > ceiling) {
                            im->policy.onPressure("cache_full", now);
                            enforcePolicyStateLocked(im);
                            wantAux = false;
                        }
                    }
                    pStart = target;
                    pEnd = end;
                    pJobId = ++im->nextJobId;
                    pToken = im->windowToken;
                    pEpoch = im->readEpoch;
                    im->abortTransfer.store(false);
                    im->reservedRanges[pStart] =
                        RangeImpl::ReservedRange{pStart, pEnd, false, pJobId};
                    if (wantAux) {
                        const uint64_t aJobId = ++im->nextJobId;
                        im->reservedRanges[aStart] =
                            RangeImpl::ReservedRange{aStart, aEnd, true, aJobId};
                        auxJob.valid = true;
                        auxJob.jobId = aJobId;
                        auxJob.start = aStart;
                        auxJob.end = aEnd;
                        auxJob.token = pToken;
                        auxJob.epoch = pEpoch;
                        auxJob.generation =
                            (im->liveRenewal && im->renewal)
                                ? im->renewal->grantGeneration()
                                : 0;
                        auxJob.url = im->url;
                        auxJob.secure = RangeAvio::secureLocator(im->url);
                        auxJob.strict = im->strict;
                        auxJob.ranged = im->ranged;
                        auxJob.hasGrant = im->hasGrant;
                        auxJob.pinnedEtag = im->etag;
                        auxJob.abort = std::make_shared<std::atomic<bool>>(false);
                        im->auxRequest = auxJob;
                        im->auxJobReady = true;
                        launchAux = true;
                    }
                    used += static_cast<uint64_t>(len) +
                            (wantAux ? static_cast<uint64_t>(aEnd - aStart + 1) : 0);
                    (void)used;
                    lookahead++;
                }
            }
        }
        if (pStart >= 0 && im->policy.autoEnabled() && im->policy.eligible())
            adaptiveTickLocked(im, liveNowNs(im));
        if (pStart < 0) {
            // No dispatchable job now (lookahead/cache full or near EOF). Wait
            // briefly for the reader to consume a window or a policy tick.
            if (!im->shutdown && !stop.stop_requested() && !im->grantTerminal &&
                !im->transportTerminal)
                im->cv.wait_for(lk, std::chrono::milliseconds(10));
            refreshPolicyStatsLocked(im, act.externalRetainedBytes);
        }
    }
    if (launchAux) im->cv.notify_all();
    if (pStart < 0) return;

    std::vector<uint8_t> body;
    std::string detail;
    const int rc = fetchAndValidate(im, pStart, pToken, body, detail,
                                    true /*countQualification*/, false /*auxiliary*/,
                                    pEpoch, &im->easy, nullptr, nullptr, nullptr, nullptr);
    const int64_t now = liveNowNs(im);
    {
        std::lock_guard<std::mutex> lk(im->m);
        for (auto it = im->reservedRanges.begin(); it != im->reservedRanges.end();) {
            if (!it->second.auxiliary && it->second.jobId == pJobId)
                it = im->reservedRanges.erase(it);
            else
                ++it;
        }
        if (rc == 0 && pToken == im->windowToken && pEpoch == im->readEpoch &&
            !im->grantTerminal && !im->transportTerminal) {
            im->pendingWindows[pStart] = std::move(body);
            drainPendingLocked(im);
        } else if (rc == kRenewalDeferred) {
            // Next iteration services the single-flight renewal first.
        } else if (rc == AVERROR_EXIT) {
            // Seek/cancellation fenced this completion.
        } else if (rc < 0) {
            if (!im->grantTerminal) {
                im->transportTerminal = true;
                im->transportTerminalError = im->lastError;
            }
            im->ahead.clear();
            im->pendingWindows.clear();
            cancelAuxLocked(im);
        }
        adaptiveTickLocked(im, now);
        enforcePolicyStateLocked(im);
        const auto act = currentActivity(im);
        refreshPolicyStatsLocked(im, act.externalRetainedBytes);
        im->cv.notify_all();
    }
}

// The read-ahead worker: fetch the window the reader asked for while the
// reader consumes the current one. Every attempt starts here on one lane; only
// after the adaptive policy qualifies does it switch to the parallel queue.
static void prefetchMain(RangeImpl* im, std::stop_token stop) {
    for (;;) {
        if (im->shutdown || stop.stop_requested()) return;
        {
            std::lock_guard<std::mutex> lk(im->m);
            if (im->grantTerminal || im->transportTerminal) return;
        }
        if (im->liveRenewal && im->renewal) {
            const int rr = serviceLiveRenewal(im, stop);
            if (rr < 0) return;
        }
        if (im->parallelQueue) {
            parallelPrefetchStep(im, stop);
            continue;
        }
        int64_t start = -1;
        uint64_t token = 0;
        {
            std::unique_lock<std::mutex> lk(im->m);
            const bool adaptiveWake =
                im->policy.autoEnabled() && im->policy.eligible() &&
                !im->policy.locked();
            if (im->liveRenewal || adaptiveWake) {
                im->cv.wait_for(lk, std::chrono::milliseconds(20), [&] {
                    return im->shutdown || stop.stop_requested() || im->grantTerminal ||
                           im->transportTerminal ||
                           (im->wantStart >= 0 && !im->ready && !im->inFlight);
                });
            } else {
                im->cv.wait(lk, [&] {
                    return im->shutdown || stop.stop_requested() ||
                           im->grantTerminal || im->transportTerminal ||
                           (im->wantStart >= 0 && !im->ready && !im->inFlight);
                });
            }
            if (im->shutdown || stop.stop_requested() || im->grantTerminal ||
                im->transportTerminal)
                return;
            if (adaptiveWake) {
                adaptiveTickLocked(im, liveNowNs(im));
                enforcePolicyStateLocked(im);
                if (!im->parallelQueue &&
                    (im->policy.state() == AdaptiveTransportPolicy::State::Parked ||
                     im->policy.state() == AdaptiveTransportPolicy::State::Backoff) &&
                    im->policy.shouldOpenLane2(liveNowNs(im))) {
                    im->policy.onLane2Opened(liveNowNs(im));
                    enforcePolicyStateLocked(im);
                    if (enterParallelLocked(im, liveNowNs(im))) continue;
                }
                if (im->liveRenewal && im->renewal &&
                    (im->renewal->renewalInFlight() ||
                     renewalDueLocked(im, liveNowNs(im))))
                    continue;
            }
            if (!(im->wantStart >= 0 && !im->ready && !im->inFlight)) continue;
            start = im->wantStart;
            token = im->wantToken;
            im->inFlight = true;
            im->abortTransfer.store(false);
            if (im->policy.autoEnabled() && im->policy.eligible())
                adaptiveTickLocked(im, liveNowNs(im));
        }
        std::vector<uint8_t> body;
        std::string detail;
        const int rc = fetchAndValidate(im, start, token, body, detail);
        if (im->liveRenewal && rc == kRenewalDeferred) {
            std::lock_guard<std::mutex> lk(im->m);
            im->inFlight = false;
            im->cv.notify_all();
            continue; // next loop drives the single-flight renewal first
        }
        {
            std::lock_guard<std::mutex> lk(im->m);
            im->inFlight = false;
            if (!im->shutdown && token == im->windowToken && !im->grantTerminal &&
                !im->transportTerminal && rc == 0) {
                im->contiguousValidatedBytes += body.size();
            }
            if (!im->shutdown && token == im->windowToken && !im->grantTerminal &&
                !im->transportTerminal) {
                im->ready = true;
                im->readyStart = start;
                im->readyBody = std::move(body);
                im->readyError = rc;
                im->readyDetail = std::move(detail);
                // The window is owed to the reader now; the reader schedules the
                // successor when it adopts this one. A failure is never refetched.
                im->wantStart = -1;
            }
            if (im->policy.autoEnabled() && im->policy.eligible()) {
                adaptiveTickLocked(im, liveNowNs(im));
                enforcePolicyStateLocked(im);
                refreshPolicyStatsLocked(
                    im, currentActivity(im).externalRetainedBytes);
            }
        }
        im->cv.notify_all();
    }
}

static int readPacket(void* opaque, uint8_t* buf, int bufSize) {
    RangeImpl* im = static_cast<RangeImpl*>(opaque);
    std::unique_lock<std::mutex> lk(im->m);
    // No stale success after cancellation, even from an already buffered window.
    if (im->cancelled || im->stop.stop_requested()) {
        im->cancelled = true;
        im->lastError = "cancelled";
        return AVERROR_EXIT;
    }
    if (im->readInterrupt && im->readInterrupt()) return AVERROR_EXIT;
    if (im->grantTerminal) return AVERROR(EIO);
    if (im->size >= 0 && im->pos >= im->size) return AVERROR_EOF;
    int64_t inWin = im->pos - im->windowPos;
    if (inWin < 0 || inWin >= (int64_t)im->window.size()) {
        const int64_t waitBegan = steadyNs();
        // The window for im->pos is not resident: adopt the read-ahead one, or
        // request it and wait. Every branch re-checks cancellation because a
        // waiting read must wake on stop, not on the next transfer boundary.
        for (;;) {
            if (im->cancelled || im->stop.stop_requested()) {
                im->cancelled = true;
                im->lastError = "cancelled";
                return AVERROR_EXIT;
            }
            if (im->readInterrupt && im->readInterrupt()) return AVERROR_EXIT;
            if (im->grantTerminal || im->transportTerminal) {
                if (im->lastError.empty()) im->lastError = im->transportTerminalError;
                return AVERROR(EIO);
            }
            if (im->parallelQueue) {
                adaptiveTickLocked(im, liveNowNs(im));
                enforcePolicyStateLocked(im);
                if (!im->ahead.empty() && im->ahead.front().start == im->pos) {
                    RangeImpl::QueuedWindow q = std::move(im->ahead.front());
                    im->ahead.pop_front();
                    im->window = std::move(q.body);
                    im->windowPos = q.start;
                    im->stats.prefetchedWindows++;
                    im->cv.notify_all();
                    break;
                }
                if (!im->ahead.empty() && im->ahead.front().start < im->pos) {
                    im->ahead.pop_front();
                    continue;
                }
                im->cv.notify_all();
                const int64_t blockBegan = steadyNs();
                im->cv.wait_for(lk, std::chrono::milliseconds(100));
                im->firstHoleWaitNs +=
                    static_cast<uint64_t>(std::max<int64_t>(0, steadyNs() - blockBegan));
                continue;
            }
            if (im->ready) {
                if (im->readyStart == im->pos) {
                    im->window = std::move(im->readyBody);
                    im->windowPos = im->readyStart;
                    im->ready = false;
                    im->stats.prefetchedWindows++;
                    const int rc = im->readyError;
                    if (rc < 0) {
                        if (!im->readyDetail.empty()) im->lastError = im->readyDetail;
                        return rc;
                    }
                    break;
                }
                // A read-ahead window for another position: drop it and request
                // the one this read needs.
                im->ready = false;
                im->readyBody.clear();
            }
            if (im->wantStart != im->pos || im->wantToken != im->windowToken ||
                im->wantStart < 0) {
                // A transfer for another position must not hold this read up: it
                // is aborted and its result invalidated by the token change.
                if (im->inFlight) im->abortTransfer.store(true);
                im->windowToken++;
                im->wantStart = im->pos;
                im->wantToken = im->windowToken;
                im->cv.notify_all();
            }
            if (im->policy.autoEnabled() && im->policy.eligible())
                adaptiveTickLocked(im, liveNowNs(im));
            const int64_t blockBegan = steadyNs();
            im->cv.wait_for(lk, std::chrono::milliseconds(100));
            im->firstHoleWaitNs +=
                static_cast<uint64_t>(std::max<int64_t>(0, steadyNs() - blockBegan));
        }
        if (im->policy.autoEnabled() && im->policy.eligible())
            adaptiveTickLocked(im, liveNowNs(im));
        im->stats.waitNs += (uint64_t)std::max<int64_t>(0, steadyNs() - waitBegan);
        // Prefetch the successor while this window is consumed (single-lane
        // path only; the parallel scheduler derives the next missing offset).
        if (!im->parallelQueue) {
            if (im->size < 0 || im->windowPos + (int64_t)im->window.size() < im->size) {
                im->wantStart = im->windowPos + (int64_t)im->window.size();
                im->wantToken = im->windowToken;
                im->cv.notify_all();
            } else {
                im->wantStart = -1;
            }
        }
        if (im->policy.autoEnabled() && im->policy.eligible()) {
            adaptiveTickLocked(im, liveNowNs(im));
            enforcePolicyStateLocked(im);
        }
        inWin = im->pos - im->windowPos;
        if (inWin < 0 || inWin >= (int64_t)im->window.size()) return AVERROR(EIO);
    }
    const int64_t off = im->pos - im->windowPos;
    const int64_t avail = (int64_t)im->window.size() - off;
    const int n = (int)std::min<int64_t>(avail, bufSize);
    const int64_t began = steadyNs();
    std::memcpy(buf, im->window.data() + off, n);
    im->stats.copyNs += (uint64_t)std::max<int64_t>(0, steadyNs() - began);
    im->stats.bytesRead += (uint64_t)n;
    im->pos += n;
    return n;
}

static int64_t seekCb(void* opaque, int64_t offset, int whence) {
    RangeImpl* im = static_cast<RangeImpl*>(opaque);
    std::lock_guard<std::mutex> lk(im->m);
    if (whence & AVSEEK_SIZE) {
        if (im->size >= 0) return im->size;
        return AVERROR(ENOSUP);
    }
    int w = whence & ~AVSEEK_SIZE;
    if (w == SEEK_END && im->size < 0) return AVERROR(ENOSUP);
    int64_t absPos = 0;
    const bool ok = w == SEEK_SET   ? (absPos = offset, true)
                    : w == SEEK_CUR ? addChecked(im->pos, offset, absPos)
                    : w == SEEK_END ? addChecked(im->size, offset, absPos)
                                    : (absPos = offset, true);
    if (!ok) return AVERROR(EOVERFLOW);
    if (absPos < 0) return AVERROR(EINVAL);
    const int64_t oldPos = im->pos;
    im->pos = absPos;
    // Inside the current window: keep it, and the read-ahead window at the old
    // successor position is still the next window this read will need. Outside:
    // drop it and invalidate any transfer for the old position, so its bytes
    // can never be adopted as the new position's window.
    const int64_t off = absPos - im->windowPos;
    const bool outside = off < 0 || off >= (int64_t)im->window.size();
    if (outside) {
        im->window.clear();
        im->windowPos = absPos;
        im->windowToken++;
        im->wantStart = -1;
        im->wantToken = im->windowToken;
        im->ready = false;
        im->readyBody.clear();
        im->abortTransfer.store(true);
        im->cv.notify_all();
    }
    // Cancel/fence both lanes on seek: no pre-seek lane completion may publish.
    if (absPos != oldPos || outside) {
        im->readEpoch++;
        if (!outside) {
            im->windowToken++;
            im->wantToken = im->windowToken;
            im->wantStart = -1;
            im->abortTransfer.store(true);
        }
        if (im->auxRequest.abort) im->auxRequest.abort->store(true);
        im->auxActiveJobId = 0;
        im->auxRequest.valid = false;
        im->auxJobReady = false;
        im->reservedRanges.clear();
        im->ahead.clear();
        im->pendingWindows.clear();
        im->policy.resetReadEpoch();
        im->expectedSequentialStart =
            im->window.empty()
                ? absPos
                : im->windowPos + static_cast<int64_t>(im->window.size());
        im->policyLastNowNs = 0;
        im->policyPrevEligible = false;
        im->policyIntervalMinRunway = 0;
        im->cv.notify_all();
    }
    if (im->liveRenewal && im->renewal) {
        const bool renewing = im->renewal->renewalInFlight();
        if (outside || renewing) {
            // A seek fences old completions through the coordinator's seek
            // epoch. During renewal it never cancels the renewal: the candidate
            // probe is re-run at the new first missing byte.
            im->renewal->onSeek(renewing ? absPos : absPos,
                                liveNowNs(im));
            if (renewing) {
                im->probeAbort.store(true);
                im->cv.notify_all();
            }
        }
    }
    return absPos;
}

RangeAvio::RangeAvio() : impl_(std::make_unique<RangeImpl>()) {}
RangeAvio::~RangeAvio() { close(); }

void RangeAvio::setStopToken(std::stop_token stop) { impl_->stop = stop; }
void RangeAvio::setReadInterrupt(std::function<bool()> pred) {
    if (!impl_) return;
    std::lock_guard<std::mutex> lk(impl_->m);
    impl_->readInterrupt = std::move(pred);
}

void RangeAvio::configureTransport(const TransportConfig& config) {
    if (!impl_) return;
    impl_->transportConfig = config;
}

bool RangeAvio::open(const std::string& url, std::string& error, RangePolicy policy,
                     const GrantExpectations* grant) {
    close();
    auto* im = impl_.get();
    // The stop token belongs to the attempt and was set before open().
    const std::stop_token stop = im->stop;
    im->url = url;
    im->strict = policy == RangePolicy::Strict;
    if (grant != nullptr) {
        // A grant-bound attempt is always strict; Standard is never a fallback.
        im->strict = true;
        if (grant->mediaUrl.empty() || grant->mediaUrl != url) {
            error = "STRICT_GRANT_MEDIA_URL_MISMATCH: expected granted media URL";
            return false;
        }
        if (!strongValidator(grant->strongEtag)) {
            error = "STRICT_GRANT_ETAG_MISMATCH: grant strong_etag is missing or not a quoted "
                    "strong validator";
            return false;
        }
        if (grant->byteLength <= 0) {
            error = "STRICT_GRANT_LENGTH_MISMATCH: grant byte_length is not positive";
            return false;
        }
        if (grant->contentEncoding != "identity") {
            error = "STRICT_GRANT_ENCODING_MISMATCH: grant content_encoding is not identity";
            return false;
        }
        const std::string gOrigin = urlOrigin(grant->mediaUrl);
        const std::string gKey = urlContentKey(grant->mediaUrl);
        if (gOrigin.empty() || gKey.empty()) {
            error = "STRICT_GRANT_UNTRUSTED_REDIRECT: granted media URL has no usable origin";
            return false;
        }
        im->hasGrant = true;
        im->grantMediaUrl = grant->mediaUrl;
        im->grantOrigin = gOrigin;
        im->grantContentKey = gKey;
        im->grantEtag = grant->strongEtag;
        im->grantLength = grant->byteLength;
        im->grantEncoding = grant->contentEncoding;
        im->grantVerified = false;
        im->grantFailure.clear();
    } else {
        im->hasGrant = false;
        im->grantMediaUrl.clear();
        im->grantOrigin.clear();
        im->grantContentKey.clear();
        im->grantEtag.clear();
        im->grantLength = 0;
        im->grantEncoding.clear();
        im->grantVerified = false;
        im->grantFailure.clear();
    }
    im->window.clear(); im->windowPos = 0; im->pos = 0;
    im->lastError.clear(); im->httpCode = 0; im->size = -1; im->ranged = false;
    im->cancelled = false; im->etag.clear(); im->lastModified.clear();
    im->pinned = false; im->pinnedStrength = media::IdentityStrength::Unknown;
    im->pinnedEtag.clear(); im->pinnedContentKey.clear(); im->pinnedSize = -1;
    im->pinnedIdentityEncoding = false;
    im->origin.clear(); im->contentKey.clear();
    im->shutdown = false; im->abortTransfer.store(false);
    im->transportTerminal = false;
    im->transportTerminalError.clear();
    im->readEpoch = 1;
    im->expectedSequentialStart = -1;
    im->parallelQueue = false;
    im->ahead.clear();
    im->pendingWindows.clear();
    im->reservedRanges.clear();
    im->nextJobId = 0;
    im->lane2Stop = false;
    im->auxJobReady = false;
    im->auxInFlight = false;
    im->auxRequest = RangeImpl::AuxJob{};
    im->auxActiveJobId = 0;
    im->lastAuxiliaryStatus = 0;
    im->policyLastNowNs = 0;
    im->policyPrevEligible = false;
    im->policyIntervalMinRunway = 0;
    im->policyLastContiguousBytes = 0;
    im->policyLastWaitNs = 0;
    im->policyLastRebuffers = 0;
    im->contiguousValidatedBytes = 0;
    im->firstHoleWaitNs = 0;
    im->policy.configure(im->transportConfig.mode,
                         im->transportConfig.sharedCacheCeilingBytes,
                         im->transportConfig.lowWaterBytes);
    im->windowToken = 1; im->wantStart = -1; im->wantToken = im->windowToken;
    im->inFlight = false; im->ready = false; im->readyStart = -1;
    im->readyBody.clear(); im->readyError = 0; im->readyDetail.clear();
    im->stats = RangeAvio::Stats{};
    im->stats.windowBytes = kWindow;
    im->rollingCount = 0; im->rollingNext = 0;
    im->liveRenewal = false;
    im->control.reset();
    im->activeExpectations = {};
    im->renewal.reset();
    im->renewalAttempt = 0;
    im->pendingCandidate.reset();
    im->probeAttempted = false;
    im->lastProbeSeekEpoch = 0;
    im->lastProbeOffset = -1;
    im->probeAbort.store(false);
    im->grantTerminal = false;
    im->expirySignal = false;
    im->expiryConfigured = false;
    im->renewalDueAtNs = 0;
    im->refillMirrored = false;
    // The transport policy belongs to the locator we were asked to open, not to
    // whatever a redirect resolves to: an https locator never downgrades.
    im->secure = secureLocator(url);
    curl_global_init(CURL_GLOBAL_DEFAULT);
    std::string handleDetail;
    if (!ensureHandle(im->easy, im->url, im->secure, handleDetail)) {
        error = "range-avio: " + handleDetail;
        return false;
    }
    im->avioBuf = (uint8_t*)av_malloc(64 * 1024);
    if (!im->avioBuf) { error = "range-avio: av_malloc failed"; close(); return false; }
    ctx_ = avio_alloc_context(im->avioBuf, 64 * 1024, 0, im, readPacket, nullptr, seekCb);
    if (!ctx_) { error = "range-avio: avio_alloc_context failed"; close(); return false; }
    ctx_->seekable = AVIO_SEEKABLE_NORMAL;
    // Probe the first window now so HTTP errors surface at open, not mid-read.
    // The same handle then serves every later window of this attempt. This
    // initial probe window never counts toward the three clean media windows.
    std::vector<uint8_t> body;
    std::string detail;
    if (fetchAndValidate(im, 0, im->windowToken, body, detail,
                         false /*countQualification*/) < 0) {
        // URL may carry credentials/signature: never echo it.
        error = im->cancelled ? "range-avio open cancelled"
                              : "range-avio open failed: " + im->lastError;
        close();
        return false;
    }
    {
        std::lock_guard<std::mutex> lk(im->m);
        im->window = std::move(body);
        im->windowPos = 0;
        im->pos = 0;
        const int64_t next = im->windowPos + (int64_t)im->window.size();
        if (im->size < 0 || next < im->size) {
            im->wantStart = next;
            im->wantToken = im->windowToken;
        }
        // The strict pinned-identity guard is satisfied only from the first
        // accepted media response of a Strict/grant attempt. Standard/manual
        // links (even with a strong ETag) stay single-lane.
        const bool adaptiveEligible =
            im->strict && im->pinned && im->pinnedStrength == media::IdentityStrength::Verified &&
            im->size > 0 && strongValidator(im->pinnedEtag) && im->pinnedIdentityEncoding &&
            !im->origin.empty() && !im->contentKey.empty() &&
            im->expectedSequentialStart == next;
        im->policy.setEligible(adaptiveEligible);
        im->policyLastNowNs = liveNowNs(im);
        im->policyPrevEligible = false;
        im->policyIntervalMinRunway = 0;
        im->policyLastContiguousBytes = im->contiguousValidatedBytes;
        im->policyLastWaitNs = im->firstHoleWaitNs;
        im->policyLastRebuffers = currentActivity(im).rebufferCount;
        refreshPolicyStatsLocked(im, currentActivity(im).externalRetainedBytes);
        if (grant != nullptr && grant->control) {
            im->liveRenewal = true;
            im->control = grant->control;
            im->activeExpectations = *grant;
            if (!im->activeExpectations.control)
                im->activeExpectations.control = im->control;
            im->renewalAttempt = grant->attempt != 0 ? grant->attempt : 1;
            im->renewal = std::make_unique<ether::DirectPlayRenewalCoordinator>();
            const uint64_t generation =
                grant->grantGeneration == 0 ? 1 : grant->grantGeneration;
            const media::DirectPlayBinding binding =
                bindingFromExpectations(im, *grant, generation);
            const int64_t now = liveNowNs(im);
            im->renewal->beginAttempt(im->renewalAttempt, binding, next, now);
            // The 20s deadline belongs to an involuntary refill episode only.
            im->renewal->endRefillDeadline();
            configureExpiryFromExpectations(im, *grant, now);
            if (im->control->refillActive()) {
                im->renewal->beginRefillDeadline(im->control->refillStartedNs());
                im->refillMirrored = true;
            }
            publishLiveStatusLocked(im, false);
        }
    }
    im->prefetch = std::thread([im, stop] { prefetchMain(im, stop); });
    return true;
}

int RangeAvio::httpCode() const { return impl_ ? impl_->httpCode : 0; }
const std::string& RangeAvio::lastError() const { static const std::string kEmpty; return impl_ ? impl_->lastError : kEmpty; }
bool RangeAvio::grantVerified() const {
    if (!impl_) return false;
    std::lock_guard<std::mutex> lk(impl_->m);
    return impl_->grantVerified;
}
std::string RangeAvio::grantFailureReason() const {
    if (!impl_) return {};
    std::lock_guard<std::mutex> lk(impl_->m);
    return impl_->grantFailure;
}
bool RangeAvio::ranged() const {
    if (!impl_) return false;
    std::lock_guard<std::mutex> lk(impl_->m);
    return impl_->ranged;
}
std::string RangeAvio::resourceIdentity() const {
    if (!impl_) return {};
    std::lock_guard<std::mutex> lk(impl_->m);
    if (!impl_->ranged) return {};
    const media::IdentityStrength strength = strengthOf(*impl_);
    return strength == media::IdentityStrength::Verified ? digestOf(*impl_, strength)
                                                         : std::string();
}
media::IdentityStrength RangeAvio::identityStrength() const {
    if (!impl_) return media::IdentityStrength::Unknown;
    std::lock_guard<std::mutex> lk(impl_->m);
    return impl_->ranged ? strengthOf(*impl_) : media::IdentityStrength::Unknown;
}
std::string RangeAvio::uncertainIdentity() const {
    if (!impl_) return {};
    std::lock_guard<std::mutex> lk(impl_->m);
    if (!impl_->ranged) return {};
    const media::IdentityStrength strength = strengthOf(*impl_);
    return strength == media::IdentityStrength::Uncertain ? digestOf(*impl_, strength)
                                                          : std::string();
}
bool RangeAvio::cancelled() const {
    if (!impl_) return false;
    std::lock_guard<std::mutex> lk(impl_->m);
    return impl_->cancelled;
}
int64_t RangeAvio::size() const {
    if (!impl_) return -1;
    std::lock_guard<std::mutex> lk(impl_->m);
    return impl_->size;
}
RangeAvio::Stats RangeAvio::stats() const {
    if (!impl_) return {};
    std::lock_guard<std::mutex> lk(impl_->m);
    refreshPolicyStatsLocked(impl_.get(), currentActivity(impl_.get()).externalRetainedBytes);
    return impl_->stats;
}

uint64_t RangeAvio::grantGeneration() const {
    if (!impl_) return 0;
    std::lock_guard<std::mutex> lk(impl_->m);
    if (!impl_->renewal) return 0;
    return impl_->renewal->grantGeneration();
}
uint64_t RangeAvio::grantRenewals() const {
    if (!impl_) return 0;
    std::lock_guard<std::mutex> lk(impl_->m);
    if (!impl_->renewal) return 0;
    return impl_->renewal->renewalsCompleted();
}
bool RangeAvio::renewalInFlight() const {
    if (!impl_) return false;
    std::lock_guard<std::mutex> lk(impl_->m);
    return impl_->renewal && impl_->renewal->renewalInFlight();
}
bool RangeAvio::grantTerminalFailure() const {
    if (!impl_) return false;
    std::lock_guard<std::mutex> lk(impl_->m);
    return impl_->grantTerminal;
}
bool RangeAvio::submitGrantRotation(uint64_t attempt, uint64_t oldGeneration,
                                    const GrantExpectations& candidate) {
    if (!impl_ || !impl_->control) return false;
    return impl_->control->submitGrantRotation(attempt, oldGeneration, candidate);
}
bool RangeAvio::submitRenewalFailure(uint64_t attempt, uint64_t oldGeneration,
                                     std::string reasonCode, std::string detail) {
    if (!impl_ || !impl_->control) return false;
    return impl_->control->submitRenewalFailure(attempt, oldGeneration, std::move(reasonCode),
                                                std::move(detail));
}

void RangeAvio::releaseContext() { ctx_ = nullptr; }

void RangeAvio::close() {
    if (impl_) {
        {
            std::lock_guard<std::mutex> lk(impl_->m);
            impl_->shutdown = true;
            impl_->lane2Stop = true;
            impl_->wantStart = -1;
            impl_->abortTransfer.store(true);
            impl_->probeAbort.store(true);
            if (impl_->auxRequest.abort) impl_->auxRequest.abort->store(true);
            impl_->auxActiveJobId = 0;
            impl_->auxRequest.valid = false;
            impl_->auxJobReady = false;
        }
        impl_->cv.notify_all();
        if (impl_->prefetch.joinable()) impl_->prefetch.join();
        if (impl_->lane2Thread.joinable()) impl_->lane2Thread.join();
        impl_->lane2ThreadStarted = false;
        // The handles are attempt-owned: destroy them only after the workers
        // that used them have stopped, never while a transfer is in flight.
        if (impl_->easy) {
            curl_easy_cleanup(impl_->easy);
            impl_->easy = nullptr;
        }
        if (impl_->easy2) {
            curl_easy_cleanup(impl_->easy2);
            impl_->easy2 = nullptr;
        }
    }
    // FFmpeg does not own a caller-supplied AVIO buffer: it must be
    // freed here (pinned FFmpeg leaves it to the embedder).
    if (ctx_) {
        av_freep(&ctx_->buffer);
        avio_context_free(&ctx_);
        ctx_ = nullptr;
        if (impl_) impl_->avioBuf = nullptr;
    }
    if (impl_) {
        if (impl_->avioBuf) { av_free(impl_->avioBuf); impl_->avioBuf = nullptr; }
        std::lock_guard<std::mutex> lk(impl_->m);
        impl_->window.clear();
        impl_->readyBody.clear();
        impl_->ready = false;
        impl_->ahead.clear();
        impl_->pendingWindows.clear();
        impl_->reservedRanges.clear();
        impl_->auxInFlight = false;
        impl_->pos = 0;
    }
    // curl_global_cleanup omitted: one-shot process, and global state
    // would break a reopen. (Matches typical embedding.)
}
} // namespace player
#else
#include "player/range_avio.hpp"
namespace player {
RangeAvio::RangeAvio() : impl_(nullptr) {}
RangeAvio::~RangeAvio() {}
void RangeAvio::setStopToken(std::stop_token) {}
void RangeAvio::setReadInterrupt(std::function<bool()>) {}
bool RangeAvio::open(const std::string&, std::string& error, RangePolicy,
                     const GrantExpectations*) { error = "range-avio: libcurl not linked"; return false; }
void RangeAvio::configureTransport(const TransportConfig&) {}
bool RangeAvio::grantVerified() const { return false; }
std::string RangeAvio::grantFailureReason() const { return {}; }
void RangeAvio::close() {}
void RangeAvio::releaseContext() {}
int RangeAvio::httpCode() const { return 0; }
const std::string& RangeAvio::lastError() const { static const std::string kEmpty; return kEmpty; }
bool RangeAvio::ranged() const { return false; }
std::string RangeAvio::resourceIdentity() const { return {}; }
media::IdentityStrength RangeAvio::identityStrength() const {
    return media::IdentityStrength::Unknown;
}
std::string RangeAvio::uncertainIdentity() const { return {}; }
bool RangeAvio::cancelled() const { return false; }
int64_t RangeAvio::size() const { return -1; }
RangeAvio::Stats RangeAvio::stats() const { return {}; }
uint64_t RangeAvio::grantGeneration() const { return 0; }
uint64_t RangeAvio::grantRenewals() const { return 0; }
bool RangeAvio::renewalInFlight() const { return false; }
bool RangeAvio::grantTerminalFailure() const { return false; }
bool RangeAvio::submitGrantRotation(uint64_t, uint64_t, const GrantExpectations&) {
    return false;
}
bool RangeAvio::submitRenewalFailure(uint64_t, uint64_t, std::string, std::string) {
    return false;
}
} // namespace player
#endif // SILO_HAVE_LIBCURL
