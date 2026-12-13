#include "player/range_avio.hpp"
#ifdef SILO_HAVE_LIBCURL
#define __STDC_CONSTANT_MACROS
extern "C" {
#include <libavformat/avformat.h>
#include <libavutil/error.h>
#include <libavutil/mem.h>
}
#include <curl/curl.h>
#include <cctype>
#include <algorithm>
#include <cstdlib>
#include <cerrno>
#include <cstring>
#ifndef ENOSUP
#define ENOSUP ENOTSUP
#endif
#include <string>
#include <vector>

namespace player {
namespace {
constexpr int64_t kWindow = 256 * 1024;
// One transfer's bounded sink + header facts. A Range-ignoring server is
// aborted as soon as its 200 status line is seen (never buffered whole).
struct HeaderSink {
    std::string contentRange;
    bool nonRange = false;
};
struct TransferSink {
    std::vector<uint8_t> body;
    const HeaderSink* headers = nullptr;
    size_t cap = 0;
    bool overflow = false;
};
size_t writeCb(void* p, size_t n, size_t m, void* u) {
    auto* s = static_cast<TransferSink*>(u);
    const size_t bytes = n * m;
    if (s->headers->nonRange || s->body.size() + bytes > s->cap) {
        s->overflow = true;
        return 0; // abort the transfer
    }
    const auto* c = static_cast<const uint8_t*>(p);
    s->body.insert(s->body.end(), c, c + bytes);
    return bytes;
}
size_t headerCb(void* p, size_t n, size_t m, void* u) {
    std::string line(static_cast<const char*>(p), n * m);
    std::string low = line;
    for (auto& ch : low) ch = (char)std::tolower((unsigned char)ch);
    auto* hs = static_cast<HeaderSink*>(u);
    if (low.rfind("http/", 0) == 0 && low.find(" 200") != std::string::npos) hs->nonRange = true;
    const std::string k = "content-range:";
    if (low.rfind(k, 0) == 0) hs->contentRange = line.substr(k.size());
    return n * m;
}
struct RangeInfo { int64_t start = -1, end = -1, total = -1; };
// Parse "bytes START-END/TOTAL" (total -1 if "*"/absent).
RangeInfo parseRange(const std::string& cr) {
    RangeInfo info;
    const auto bytes = cr.find("bytes");
    if (bytes == std::string::npos) return info;
    std::sscanf(cr.c_str() + bytes, "bytes %lld-%lld/%lld", (long long*)&info.start,
                (long long*)&info.end, (long long*)&info.total);
    if (cr.find("/*") != std::string::npos) info.total = -1;
    return info;
}
} // namespace

struct RangeImpl {
    std::string url;
    std::vector<uint8_t> window;      // ranged mode
    int64_t windowPos = 0;            // file offset of window[0]
    int64_t pos = 0;
    uint8_t* avioBuf = nullptr;
    int httpCode = 0;
    int64_t size = -1;
    bool ranged = false;
    std::string lastError;
};

// One Range GET into `out`. Returns curl code; sets httpCode/total.
static CURLcode fetch(RangeImpl* im, int64_t start, int64_t end,
                      std::vector<uint8_t>& out, long& code, RangeInfo& info, std::string& errOut) {
    CURL* c = curl_easy_init();
    if (!c) return CURLE_FAILED_INIT;
    HeaderSink hs;
    TransferSink sink;
    sink.headers = &hs;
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
    curl_easy_setopt(c, CURLOPT_HEADERDATA, &hs);
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_MAXREDIRS, 10L);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 60L);
    curl_easy_setopt(c, CURLOPT_USERAGENT, "silo-webos-native/range-avio");
    curl_easy_setopt(c, CURLOPT_ERRORBUFFER, errbuf.data());
    // Only plain HTTP(S), including after redirects.
    curl_easy_setopt(c, CURLOPT_PROTOCOLS, (long)(CURLPROTO_HTTP | CURLPROTO_HTTPS));
    curl_easy_setopt(c, CURLOPT_REDIR_PROTOCOLS, (long)(CURLPROTO_HTTP | CURLPROTO_HTTPS));
    CURLcode rc = curl_easy_perform(c);
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
    curl_slist_free_all(hdrs);
    curl_easy_cleanup(c);
    info = parseRange(hs.contentRange);
    out = std::move(sink.body);
    if (hs.nonRange) {
        errOut = "server ignored the Range request (HTTP 200): refusing an unbounded download";
        return CURLE_WRITE_ERROR;
    }
    if (sink.overflow) {
        errOut = "response exceeded the requested range window";
        return CURLE_WRITE_ERROR;
    }
    if (rc != CURLE_OK) errOut = errbuf.c_str();
    return rc;
}

// Fill window at im->pos (ranged) or load memory fallback. 0 ok, <0 AVERROR.
static int fillWindow(RangeImpl* im) {
    const int64_t start = im->pos;
    int64_t end = start + kWindow - 1;
    if (im->size >= 0 && end >= im->size) end = im->size - 1;
    if (end < start) return AVERROR_EOF;
    std::vector<uint8_t> body;
    long code = 0;
    RangeInfo info;
    std::string curlErr;
    CURLcode rc = fetch(im, start, end, body, code, info, curlErr);
    im->httpCode = (int)code;
    if (rc != CURLE_OK) {
        im->lastError = "curl: " + curlErr + " (HTTP " + std::to_string(code) + ")";
        return AVERROR(EIO);
    }
    if (code != 206) {
        im->lastError = "HTTP " + std::to_string(code) + " for range " +
                        std::to_string(start) + "-" + std::to_string(end);
        return AVERROR(EIO);
    }
    // Validate the returned range against the request: a server that lies
    // about offsets would silently corrupt playback.
    if (info.start != start) {
        im->lastError = "Content-Range start " + std::to_string(info.start) +
                        " != requested " + std::to_string(start);
        return AVERROR(EIO);
    }
    if (info.end < info.start) {
        im->lastError = "invalid Content-Range end";
        return AVERROR(EIO);
    }
    if (info.end - info.start + 1 != (int64_t)body.size()) {
        im->lastError = "Content-Range length mismatch (body " + std::to_string(body.size()) +
                        ", range " + std::to_string(info.end - info.start + 1) + ")";
        return AVERROR(EIO);
    }
    im->ranged = true;
    if (info.total >= 0) im->size = info.total;
    im->window = std::move(body);
    im->windowPos = start;
    return 0;
}

static int readPacket(void* opaque, uint8_t* buf, int bufSize) {
    RangeImpl* im = static_cast<RangeImpl*>(opaque);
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
    int64_t absPos = (w == SEEK_SET) ? offset : (w == SEEK_CUR) ? im->pos + offset
                     : (w == SEEK_END) ? im->size + offset : offset;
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

bool RangeAvio::open(const std::string& url, std::string& error) {
    close();
    impl_->url = url;
    impl_->lastError.clear(); impl_->httpCode = 0; impl_->size = -1; impl_->ranged = false;
    impl_->pos = 0; impl_->window.clear(); impl_->windowPos = 0;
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
        error = "range-avio open failed: " + impl_->lastError;
        close();
        return false;
    }
    impl_->pos = 0;
    return true;
}

int RangeAvio::httpCode() const { return impl_ ? impl_->httpCode : 0; }
const std::string& RangeAvio::lastError() const { static const std::string kEmpty; return impl_ ? impl_->lastError : kEmpty; }
bool RangeAvio::ranged() const { return impl_ && impl_->ranged; }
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
bool RangeAvio::open(const std::string&, std::string& error) { error = "range-avio: libcurl not linked"; return false; }
void RangeAvio::close() {}
void RangeAvio::releaseContext() {}
int RangeAvio::httpCode() const { return 0; }
const std::string& RangeAvio::lastError() const { static const std::string kEmpty; return kEmpty; }
bool RangeAvio::ranged() const { return false; }
int64_t RangeAvio::size() const { return -1; }
} // namespace player
#endif // SILO_HAVE_LIBCURL
