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
size_t writeCb(void* p, size_t n, size_t m, void* u) {
    auto* v = static_cast<std::vector<uint8_t>*>(u);
    const auto* c = static_cast<const uint8_t*>(p);
    v->insert(v->end(), c, c + n * m);
    return n * m;
}
struct HeaderSink { std::string contentRange; };
size_t headerCb(void* p, size_t n, size_t m, void* u) {
    std::string line(static_cast<const char*>(p), n * m);
    const std::string k = "content-range:";
    std::string low = line;
    for (auto& ch : low) ch = (char)std::tolower((unsigned char)ch);
    if (low.rfind(k, 0) == 0) static_cast<HeaderSink*>(u)->contentRange = line.substr(k.size());
    return n * m;
}
// Parse "bytes START-END/TOTAL" -> total (-1 if "*"/absent)
int64_t parseTotal(const std::string& cr) {
    auto slash = cr.find('/');
    if (slash == std::string::npos) return -1;
    std::string t = cr.substr(slash + 1);
    t.erase(0, t.find_first_not_of(" \t\r\n"));
    if (t.empty() || t[0] == '*') return -1;
    return std::strtoll(t.c_str(), nullptr, 10);
}
} // namespace

struct RangeImpl {
    std::string url;
    std::vector<uint8_t> window;      // ranged mode
    int64_t windowPos = 0;            // file offset of window[0]
    std::vector<uint8_t> memory;      // fallback: whole body
    bool memoryMode = false;
    int64_t pos = 0;
    uint8_t* avioBuf = nullptr;
    int httpCode = 0;
    int64_t size = -1;
    bool ranged = false;
    std::string lastError;
};

// One Range GET into `out`. Returns curl code; sets httpCode/total.
static CURLcode fetch(RangeImpl* im, int64_t start, int64_t end,
                      std::vector<uint8_t>& out, long& code, int64_t& total, std::string& errOut) {
    CURL* c = curl_easy_init();
    if (!c) return CURLE_FAILED_INIT;
    std::vector<uint8_t> sink;
    HeaderSink hs;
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
    // shortcut: CURLOPT_PROTOCOLS check omitted; URL comes from our own
    // spike.url / app config, not untrusted input.
    CURLcode rc = curl_easy_perform(c);
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
    curl_slist_free_all(hdrs);
    curl_easy_cleanup(c);
    total = parseTotal(hs.contentRange);
    out = std::move(sink);
    if (rc != CURLE_OK)
        errOut = errbuf.c_str();
    return rc;
}

// Fill window at im->pos (ranged) or load memory fallback. 0 ok, <0 AVERROR.
static int fillWindow(RangeImpl* im) {
    if (im->memoryMode) return 0;
    const int64_t start = im->pos;
    int64_t end = start + kWindow - 1;
    if (im->size >= 0 && end >= im->size) end = im->size - 1;
    if (end < start) return AVERROR_EOF;
    std::vector<uint8_t> body;
    long code = 0;
    int64_t total = -1;
    std::string curlErr;
    CURLcode rc = fetch(im, start, end, body, code, total, curlErr);
    im->httpCode = (int)code;
    if (rc != CURLE_OK) {
        im->lastError = "curl: " + curlErr + " (HTTP " + std::to_string(code) + ")";
        return AVERROR(EIO);
    }
    if (code == 200) {
        // Server ignored Range: download is the whole body -> memory fallback.
        im->memory = std::move(body);
        im->memoryMode = true;
        im->ranged = false;
        im->size = (int64_t)im->memory.size();
        return 0;
    }
    if (code != 206) {
        im->lastError = "HTTP " + std::to_string(code) + " for range " +
                           std::to_string(start) + "-" + std::to_string(end);
        return AVERROR(EIO);
    }
    im->ranged = true;
    if (total >= 0) im->size = total;
    im->window = std::move(body);
    im->windowPos = start;
    return 0;
}

static int readPacket(void* opaque, uint8_t* buf, int bufSize) {
    RangeImpl* im = static_cast<RangeImpl*>(opaque);
    if (im->memoryMode) {
        if (im->pos >= (int64_t)im->memory.size()) return AVERROR_EOF;
        int64_t avail = (int64_t)im->memory.size() - im->pos;
        int n = (int)std::min<int64_t>(avail, bufSize);
        std::memcpy(buf, im->memory.data() + im->pos, n);
        im->pos += n;
        return n;
    }
    if (im->size >= 0 && im->pos >= im->size) return AVERROR_EOF;
    const int64_t inWin = im->pos - im->windowPos;
    if (inWin < 0 || inWin >= (int64_t)im->window.size()) {
        int rc = fillWindow(im);
        if (rc < 0) return rc;
        if (im->memoryMode) return readPacket(opaque, buf, bufSize);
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
    impl_->memory.clear(); impl_->memoryMode = false;
    curl_global_init(CURL_GLOBAL_DEFAULT);
    impl_->avioBuf = (uint8_t*)av_malloc(64 * 1024);
    if (!impl_->avioBuf) { error = "range-avio: av_malloc failed"; return false; }
    ctx_ = avio_alloc_context(impl_->avioBuf, 64 * 1024, 0, impl_.get(), readPacket, nullptr, seekCb);
    if (!ctx_) { error = "range-avio: avio_alloc_context failed"; close(); return false; }
    ctx_->seekable = AVIO_SEEKABLE_NORMAL;
    // Probe first window now so HTTP errors surface at open, not mid-read.
    impl_->pos = 0;
    if (fillWindow(impl_.get()) < 0) {
        error = "range-avio open failed for " + url + ": " + impl_->lastError;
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
        impl_->window.clear(); impl_->memory.clear(); impl_->memoryMode = false;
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
