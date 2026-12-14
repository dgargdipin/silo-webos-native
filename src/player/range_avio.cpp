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
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstring>
#ifndef ENOSUP
#define ENOSUP ENOTSUP
#endif
#include <limits>
#include <string>
#include <string_view>
#include <vector>

#include "media/redact.hpp"
#include "player/artifact_hash.hpp"

namespace player {
namespace {

constexpr int64_t kWindow = 256 * 1024;
constexpr long kMaxRedirects = 10;
constexpr int64_t kMaxErrorField = 64;

// Per-response facts, reset on every status line so a redirect hop cannot
// leak its Content-Range/validators into the final response.
struct ResponseMeta {
    int status = 0;
    std::string contentRange;
    std::string etag;
    std::string lastModified;
    int64_t contentLength = -1;
};

struct TransferSink {
    std::vector<uint8_t> body;
    const ResponseMeta* meta = nullptr;
    std::stop_token stop;
    size_t cap = 0;
    bool overflow = false;
};

enum class FetchOutcome { Ok, Cancelled, Refused, Overflow, Transport };

struct RangeInfo {
    int64_t start = -1;
    int64_t end = -1;
    int64_t total = -1; // -1 when the response used "*"
    bool ok = false;
};

size_t writeCb(void* p, size_t n, size_t m, void* u) {
    auto* s = static_cast<TransferSink*>(u);
    if (s->stop.stop_requested()) return 0;      // abort: cancellation
    if (s->meta->status == 200) return 0;        // abort: whole-body response
    const size_t bytes = n * m;
    if (bytes > s->cap - s->body.size()) {
        s->overflow = true;
        return 0; // abort: server sent more than the requested window
    }
    const auto* c = static_cast<const uint8_t*>(p);
    s->body.insert(s->body.end(), c, c + bytes);
    return bytes;
}

int xferinfoCb(void* u, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
    return static_cast<const std::stop_token*>(u)->stop_requested() ? 1 : 0;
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

// A validator is strong only without the W/ weakness marker: a weak one may
// change for identical bytes, so it cannot stand in for an unknown length.
bool strongValidator(const std::string& etag) {
    return !etag.empty() && etag.rfind("W/", 0) != 0;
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
    if (low.rfind("content-range:", 0) == 0) hs->contentRange = value("content-range:");
    else if (low.rfind("etag:", 0) == 0) hs->etag = value("etag:");
    else if (low.rfind("last-modified:", 0) == 0) hs->lastModified = value("last-modified:");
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
    std::vector<uint8_t> window;      // ranged mode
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
    // LOCATOR CONTINUITY: the effective locator of the first window. Every
    // later window must resolve to the same one.
    std::string origin;
    std::string contentKey;
    // Transport policy of the locator open() was given, fixed there: a later
    // hop can never relax it.
    bool secure = false;
    std::string lastError;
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
    if (im.origin.empty()) return media::IdentityStrength::Unknown;
    if (strongValidator(im.etag)) return media::IdentityStrength::Verified;
    if (im.size >= 0) return media::IdentityStrength::Uncertain;
    return media::IdentityStrength::Unknown;
}

// DURABLE MEDIA IDENTITY, as a digest of the facts behind an opened locator.
// The digest (never the facts) is what a caller publishes, so no header text or
// URL part leaves this file. The strength word is part of the input, so an
// uncertain identity can never hash to the same value as a verified one.
static std::string digestOf(const RangeImpl& im, media::IdentityStrength strength) {
    const bool verified = strength == media::IdentityStrength::Verified;
    const std::string facts = std::string(verified ? "verified" : "uncertain") + "\n" +
                              im.contentKey + "\n" + std::to_string(im.size) + "\n" +
                              (verified ? im.etag : std::string());
    return sha256Hex(facts.data(), facts.size());
}

// One Range GET into `body`. Returns the classified outcome; `detail` names
// the transport failure for a non-Ok result.
static FetchOutcome fetch(RangeImpl* im, int64_t start, int64_t end,
                          std::vector<uint8_t>& body, long& http, ResponseMeta& meta,
                          std::string& detail, std::string& effective) {
    if (im->stop.stop_requested()) {
        im->cancelled = true;
        return FetchOutcome::Cancelled;
    }
    CURL* c = curl_easy_init();
    if (!c) {
        detail = "curl_easy_init failed";
        return FetchOutcome::Transport;
    }
    TransferSink sink;
    sink.meta = &meta;
    sink.stop = im->stop;
    sink.cap = (size_t)(end - start + 1);
    char range[64];
    std::snprintf(range, sizeof(range), "%lld-%lld", (long long)start, (long long)end);
    struct curl_slist* hdrs = curl_slist_append(nullptr, (std::string("Range: bytes=") + range).c_str());
    std::string errbuf(CURL_ERROR_SIZE, '\0');
    curl_easy_setopt(c, CURLOPT_URL, im->url.c_str());
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdrs);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, writeCb);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &sink);
    curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, headerCb);
    curl_easy_setopt(c, CURLOPT_HEADERDATA, &meta);
    curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, xferinfoCb);
    curl_easy_setopt(c, CURLOPT_XFERINFODATA, &sink.stop);
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_MAXREDIRS, kMaxRedirects);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 60L);
    curl_easy_setopt(c, CURLOPT_USERAGENT, "silo-webos-native/range-avio");
    curl_easy_setopt(c, CURLOPT_ERRORBUFFER, errbuf.data());
    // Only plain HTTP(S), and the locator's own scheme is a floor for every hop:
    // an https locator may not be redirected to http at any point of the chain.
    // curl then refuses the hop before it issues the request.
    curl_easy_setopt(c, CURLOPT_PROTOCOLS, (long)(CURLPROTO_HTTP | CURLPROTO_HTTPS));
    curl_easy_setopt(c, CURLOPT_REDIR_PROTOCOLS,
                     im->secure ? (long)CURLPROTO_HTTPS : (long)(CURLPROTO_HTTP | CURLPROTO_HTTPS));
    const CURLcode rc = curl_easy_perform(c);
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &http);
    char* effectiveUrl = nullptr;
    curl_easy_getinfo(c, CURLINFO_EFFECTIVE_URL, &effectiveUrl);
    if (effectiveUrl) effective = effectiveUrl;
    curl_slist_free_all(hdrs);
    curl_easy_cleanup(c);
    body = std::move(sink.body);
    if (sink.stop.stop_requested() || rc == CURLE_ABORTED_BY_CALLBACK) {
        im->cancelled = true;
        return FetchOutcome::Cancelled;
    }
    if (meta.status == 200 || http == 200) {
        detail = "server ignored the Range request (HTTP 200): refusing an unbounded download";
        return FetchOutcome::Refused;
    }
    if (sink.overflow) {
        detail = "response exceeded the requested range window";
        return FetchOutcome::Overflow;
    }
    if (rc != CURLE_OK) {
        if (rc == CURLE_UNSUPPORTED_PROTOCOL && im->secure) {
            // curl refused a hop rather than downgrade the locator's transport.
            detail = "redirect refused: an https locator may not continue over http";
            return FetchOutcome::Transport;
        }
        const bool cut = rc == CURLE_PARTIAL_FILE || rc == CURLE_GOT_NOTHING || rc == CURLE_RECV_ERROR;
        detail = std::string(cut ? "truncated or disconnected: " : "curl: ") + media::redactText(errbuf);
        return FetchOutcome::Transport;
    }
    return FetchOutcome::Ok;
}

// Fill the window at im->pos. 0 ok, <0 AVERROR (AVERROR_EXIT when cancelled).
static int fillWindow(RangeImpl* im) {
    if (im->stop.stop_requested()) {
        im->cancelled = true;
        im->lastError = "cancelled";
        return AVERROR_EXIT;
    }
    const int64_t start = im->pos;
    int64_t end = 0;
    if (!addChecked(start, kWindow - 1, end)) {
        // A wrapped end would look like EOF and be reported as a clean end.
        im->lastError = "range window overflows at offset " + std::to_string(start);
        return AVERROR(EIO);
    }
    if (im->size >= 0 && end >= im->size) end = im->size - 1;
    if (end < start) return AVERROR_EOF;

    std::vector<uint8_t> body;
    long http = 0;
    ResponseMeta meta;
    std::string detail;
    std::string effective;
    const FetchOutcome outcome = fetch(im, start, end, body, http, meta, detail, effective);
    im->httpCode = (int)http;
    switch (outcome) {
        case FetchOutcome::Cancelled:
            im->lastError = "cancelled";
            return AVERROR_EXIT;
        case FetchOutcome::Refused:
        case FetchOutcome::Overflow:
            im->lastError = detail;
            return AVERROR(EIO);
        case FetchOutcome::Transport:
            im->lastError = detail + " (HTTP " + std::to_string(http) + ")";
            return AVERROR(EIO);
        case FetchOutcome::Ok:
            break;
    }
    if (http != 206) {
        im->lastError = "HTTP " + std::to_string(http) + " for range " +
                        std::to_string(start) + "-" + std::to_string(end);
        return AVERROR(EIO);
    }
    // Validate the returned range against the request: a server that lies
    // about offsets would silently corrupt playback.
    const RangeInfo info = parseContentRange(meta.contentRange);
    if (!info.ok) {
        im->lastError = "malformed Content-Range \"" + shortField(meta.contentRange) + "\"";
        return AVERROR(EIO);
    }
    if (info.start != start) {
        im->lastError = "Content-Range start " + std::to_string(info.start) +
                        " != requested " + std::to_string(start);
        return AVERROR(EIO);
    }
    if (info.end > end) {
        im->lastError = "Content-Range end " + std::to_string(info.end) +
                        " beyond requested window end " + std::to_string(end);
        return AVERROR(EIO);
    }
    if (info.total >= 0) {
        if (info.end >= info.total) {
            im->lastError = "Content-Range end " + std::to_string(info.end) +
                            " past total " + std::to_string(info.total);
            return AVERROR(EIO);
        }
        if (im->size >= 0 && info.total != im->size) {
            im->lastError = "resource total changed mid-stream (" + std::to_string(im->size) +
                            " -> " + std::to_string(info.total) + ")";
            return AVERROR(EIO);
        }
    }
    // A server may only shorten the window at EOF, never arbitrarily.
    const int64_t windowEnd = (info.total >= 0 && end >= info.total) ? info.total - 1 : end;
    if (info.end != windowEnd) {
        im->lastError = "Content-Range end " + std::to_string(info.end) +
                        " != requested window end " + std::to_string(windowEnd);
        return AVERROR(EIO);
    }
    const int64_t rangeLen = info.end - info.start + 1;
    if ((int64_t)body.size() != rangeLen) {
        im->lastError = body.size() < (size_t)rangeLen
                            ? "truncated body: " + std::to_string(body.size()) + " of " +
                                  std::to_string(rangeLen) + " range bytes"
                            : "body larger than the validated Content-Range";
        return AVERROR(EIO);
    }
    if (meta.contentLength >= 0 && meta.contentLength != rangeLen) {
        im->lastError = "Content-Length " + std::to_string(meta.contentLength) +
                        " != Content-Range length " + std::to_string(rangeLen);
        return AVERROR(EIO);
    }
    // LOCATOR CONTINUITY, checked before any validator from this response is
    // adopted: every window must resolve to the locator the first one did.
    // A redirect may re-resolve the transfer inside one locator (a CDN hands out
    // edges that way), but a different origin, path or content-selecting query
    // is a different resource: it can carry any bytes at all — another episode,
    // of the same length, with the same ETag string — and an entity tag is
    // scoped to the resource that issued it, so a matching tag on another path
    // proves nothing about the bytes already read from this one.
    const std::string origin = urlOrigin(effective);
    // Userinfo/query values may carry credentials: the diagnostic shows the
    // same redacted form used for any other URI.
    const auto show = [](const std::string& url) { return shortField(media::redactUri(url)); };
    if (!origin.empty()) {
        // Transport policy again, after the transfer: the chain must never end
        // on a scheme the locator did not authorize.
        if (!RangeAvio::redirectHopAllowed(im->secure, effective)) {
            im->lastError = "effective resource downgraded from https to " + show(origin);
            return AVERROR(EIO);
        }
        const std::string key = urlContentKey(effective);
        if (im->origin.empty()) {
            im->origin = origin;
            im->contentKey = key;
        } else if (key != im->contentKey) {
            // The selector can contain content identifiers; publish only a
            // short digest of each side, never the query text itself.
            im->lastError = "effective resource changed across requests: content selector " +
                            shortField(sha256Hex(im->contentKey.data(), im->contentKey.size())) +
                            " -> " + shortField(sha256Hex(key.data(), key.size()));
            return AVERROR(EIO);
        }
    }
    // REPRESENTATION VALIDATION: a changed validator means the bytes behind the
    // same locator are different, so continuing would splice two resources. A
    // validator that first appears says nothing about earlier windows, but
    // once held it must stay present and equal: losing it drops the proof.
    const auto checkValidator = [&](const std::string& got, std::string& held, const char* name) {
        if (held.empty()) {
            if (!got.empty()) held = got;
            return true;
        }
        if (got == held) return true;
        im->lastError = std::string("resource changed mid-stream: ") + name + " " +
                        shortField(held) +
                        (got.empty() ? " is missing from this response"
                                     : " -> " + shortField(got));
        return false;
    };
    if (!checkValidator(meta.etag, im->etag, "ETag")) return AVERROR(EIO);
    if (!checkValidator(meta.lastModified, im->lastModified, "Last-Modified")) return AVERROR(EIO);

    im->ranged = true;
    if (info.total >= 0) im->size = info.total;
    im->window = std::move(body);
    im->windowPos = start;
    // lastError describes the most recent transfer: a later success clears it,
    // so a stale failure cannot turn a genuine end of input into a fault.
    im->lastError.clear();
    return 0;
}

static int readPacket(void* opaque, uint8_t* buf, int bufSize) {
    RangeImpl* im = static_cast<RangeImpl*>(opaque);
    // No stale success after cancellation, even from an already buffered window.
    if (im->cancelled || im->stop.stop_requested()) {
        im->cancelled = true;
        im->lastError = "cancelled";
        return AVERROR_EXIT;
    }
    if (im->size >= 0 && im->pos >= im->size) return AVERROR_EOF;
    const int64_t inWin = im->pos - im->windowPos;
    if (inWin < 0 || inWin >= (int64_t)im->window.size()) {
        int rc = fillWindow(im);
        if (rc < 0) return rc;
        if (im->window.empty()) return AVERROR_EOF;
    }
    const int64_t off = im->pos - im->windowPos;
    int64_t avail = (int64_t)im->window.size() - off;
    int n = (int)std::min<int64_t>(avail, bufSize);
    std::memcpy(buf, im->window.data() + off, n);
    im->pos += n;
    return n;
}

static int64_t seekCb(void* opaque, int64_t offset, int whence) {
    RangeImpl* im = static_cast<RangeImpl*>(opaque);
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
    im->pos = absPos;
    // Inside the current window: keep it. Outside: drop (next read refills).
    const int64_t off = absPos - im->windowPos;
    if (off < 0 || off >= (int64_t)im->window.size()) {
        im->window.clear();
        im->windowPos = absPos;
    }
    return absPos;
}

RangeAvio::RangeAvio() : impl_(std::make_unique<RangeImpl>()) {}
RangeAvio::~RangeAvio() { close(); }

void RangeAvio::setStopToken(std::stop_token stop) { impl_->stop = stop; }

bool RangeAvio::open(const std::string& url, std::string& error) {
    close();
    impl_->url = url;
    impl_->lastError.clear(); impl_->httpCode = 0; impl_->size = -1; impl_->ranged = false;
    impl_->pos = 0; impl_->window.clear(); impl_->windowPos = 0;
    impl_->cancelled = false; impl_->etag.clear(); impl_->lastModified.clear();
    impl_->origin.clear(); impl_->contentKey.clear();
    // The transport policy belongs to the locator we were asked to open, not to
    // whatever a redirect resolves to: an https locator never downgrades.
    impl_->secure = secureLocator(url);
    curl_global_init(CURL_GLOBAL_DEFAULT);
    impl_->avioBuf = (uint8_t*)av_malloc(64 * 1024);
    if (!impl_->avioBuf) { error = "range-avio: av_malloc failed"; return false; }
    ctx_ = avio_alloc_context(impl_->avioBuf, 64 * 1024, 0, impl_.get(), readPacket, nullptr, seekCb);
    if (!ctx_) { error = "range-avio: avio_alloc_context failed"; close(); return false; }
    ctx_->seekable = AVIO_SEEKABLE_NORMAL;
    // Probe first window now so HTTP errors surface at open, not mid-read.
    impl_->pos = 0;
    if (fillWindow(impl_.get()) < 0) {
        // URL may carry credentials/signature: never echo it.
        error = impl_->cancelled ? "range-avio open cancelled"
                                 : "range-avio open failed: " + impl_->lastError;
        close();
        return false;
    }
    impl_->pos = 0;
    return true;
}

int RangeAvio::httpCode() const { return impl_ ? impl_->httpCode : 0; }
const std::string& RangeAvio::lastError() const { static const std::string kEmpty; return impl_ ? impl_->lastError : kEmpty; }
bool RangeAvio::ranged() const { return impl_ && impl_->ranged; }
std::string RangeAvio::resourceIdentity() const {
    if (!impl_ || !impl_->ranged) return {};
    const media::IdentityStrength strength = strengthOf(*impl_);
    return strength == media::IdentityStrength::Verified ? digestOf(*impl_, strength)
                                                         : std::string();
}
media::IdentityStrength RangeAvio::identityStrength() const {
    return impl_ && impl_->ranged ? strengthOf(*impl_) : media::IdentityStrength::Unknown;
}
std::string RangeAvio::uncertainIdentity() const {
    if (!impl_ || !impl_->ranged) return {};
    const media::IdentityStrength strength = strengthOf(*impl_);
    return strength == media::IdentityStrength::Uncertain ? digestOf(*impl_, strength)
                                                          : std::string();
}
bool RangeAvio::cancelled() const { return impl_ && impl_->cancelled; }
int64_t RangeAvio::size() const { return impl_ ? impl_->size : -1; }

void RangeAvio::releaseContext() { ctx_ = nullptr; }

void RangeAvio::close() {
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
        impl_->window.clear();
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
bool RangeAvio::open(const std::string&, std::string& error) { error = "range-avio: libcurl not linked"; return false; }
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
} // namespace player
#endif // SILO_HAVE_LIBCURL
