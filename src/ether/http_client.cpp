#include "ether/http_client.hpp"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cstdint>
#include <mutex>
#include <string>
#include <utility>

#include "media/redact.hpp"

namespace ether {

const char* httpErrorName(HttpError error) {
    switch (error) {
        case HttpError::Ok: return "ok";
        case HttpError::Cancelled: return "cancelled";
        case HttpError::Timeout: return "timeout";
        case HttpError::TooLarge: return "too_large";
        case HttpError::TooManyRedirects: return "too_many_redirects";
        case HttpError::Transport: return "transport";
        case HttpError::Status: return "status";
        case HttpError::InvalidUrl: return "invalid_url";
        case HttpError::UnsafeRedirect: return "unsafe_redirect";
    }
    return "unknown";
}

const char* problemFamilyName(ProblemFamily family) {
    switch (family) {
        case ProblemFamily::None: return "none";
        case ProblemFamily::BadRequest: return "bad_request";
        case ProblemFamily::Unauthorized: return "unauthorized";
        case ProblemFamily::Forbidden: return "forbidden";
        case ProblemFamily::NotFound: return "not_found";
        case ProblemFamily::Conflict: return "conflict";
        case ProblemFamily::Unplayable: return "unplayable";
        case ProblemFamily::RateLimited: return "rate_limited";
        case ProblemFamily::ServerError: return "server_error";
        case ProblemFamily::Unavailable: return "unavailable";
        case ProblemFamily::Unexpected: return "unexpected";
    }
    return "unknown";
}

namespace {

std::string lowerAscii(std::string text) {
    for (char& c : text)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return text;
}

bool hostCharAllowed(unsigned char c) {
    // Hostname / IPv6 literal characters. No whitespace, userinfo, path
    // delimiters or backslashes may slip into the authority.
    if (c <= 0x20 || c == 0x7f) return false;
    return c != '/' && c != '?' && c != '#' && c != '@' && c != '\\' && c != '[' && c != ']';
}

ProblemFamily familyFor(long status) {
    switch (status) {
        case 400: return ProblemFamily::BadRequest;
        case 401: return ProblemFamily::Unauthorized;
        case 403: return ProblemFamily::Forbidden;
        case 404: return ProblemFamily::NotFound;
        case 409: return ProblemFamily::Conflict;
        case 422: return ProblemFamily::Unplayable;
        case 429: return ProblemFamily::RateLimited;
        case 500: return ProblemFamily::ServerError;
        case 503: return ProblemFamily::Unavailable;
        default: return status >= 200 && status < 300 ? ProblemFamily::None : ProblemFamily::Unexpected;
    }
}

} // namespace

bool parseHttpUrl(const std::string& url, ParsedHttpUrl& out, std::string& error) {
    out = {};
    error.clear();
    if (url.empty()) {
        error = "URL is empty";
        return false;
    }
    for (unsigned char c : url) {
        if (c <= 0x20 || c == 0x7f) {
            error = "URL contains whitespace or a control character";
            return false;
        }
    }
    const auto schemeEnd = url.find("://");
    if (schemeEnd == std::string::npos) {
        error = "URL has no scheme";
        return false;
    }
    const std::string scheme = lowerAscii(url.substr(0, schemeEnd));
    if (scheme != "http" && scheme != "https") {
        error = "unsupported URL scheme \"" + url.substr(0, schemeEnd) + "\"";
        return false;
    }
    const std::string rest = url.substr(schemeEnd + 3);
    const auto authorityEnd = rest.find_first_of("/?#");
    const std::string authority = rest.substr(0, authorityEnd);
    if (authority.empty()) {
        error = "URL has no host";
        return false;
    }
    if (authority.find('@') != std::string::npos) {
        error = "URL carries userinfo";
        return false;
    }
    std::string host;
    std::string portText;
    bool hasPort = false;
    if (authority.front() == '[') {
        const auto close = authority.find(']');
        if (close == std::string::npos || close <= 1) {
            error = "URL has a malformed IPv6 host";
            return false;
        }
        host = authority.substr(1, close - 1);
        if (close + 1 < authority.size()) {
            if (authority[close + 1] != ':') {
                error = "URL has malformed authority after host";
                return false;
            }
            portText = authority.substr(close + 2);
            hasPort = true;
        }
    } else {
        const auto colon = authority.find(':');
        if (colon != std::string::npos) {
            if (authority.find(':', colon + 1) != std::string::npos) {
                error = "URL has malformed host/port";
                return false;
            }
            host = authority.substr(0, colon);
            portText = authority.substr(colon + 1);
            hasPort = true;
        } else {
            host = authority;
        }
    }
    if (host.empty()) {
        error = "URL has no host";
        return false;
    }
    for (unsigned char c : host) {
        if (!hostCharAllowed(c)) {
            error = "URL host contains an invalid character";
            return false;
        }
    }
    int port = scheme == "https" ? 443 : 80;
    if (hasPort) {
        if (portText.empty()) {
            error = "URL port is empty";
            return false;
        }
        int parsed = 0;
        for (char c : portText) {
            if (c < '0' || c > '9') {
                error = "URL port is not numeric";
                return false;
            }
            parsed = parsed * 10 + (c - '0');
            if (parsed > 65535) {
                error = "URL port is out of range";
                return false;
            }
        }
        if (parsed <= 0) {
            error = "URL port is out of range";
            return false;
        }
        port = parsed;
    }
    std::string pathAndQuery;
    if (authorityEnd != std::string::npos) {
        pathAndQuery = rest.substr(authorityEnd);
        const auto fragment = pathAndQuery.find('#');
        if (fragment != std::string::npos) pathAndQuery.resize(fragment);
    }
    out.scheme = scheme;
    out.host = lowerAscii(host);
    out.port = port;
    out.pathAndQuery = std::move(pathAndQuery);
    return true;
}

bool redirectTargetAllowed(const ParsedHttpUrl& from, const ParsedHttpUrl& to,
                           std::string& error) {
    error.clear();
    if ((from.scheme != "http" && from.scheme != "https") ||
        (to.scheme != "http" && to.scheme != "https")) {
        error = "redirect scheme is not http or https";
        return false;
    }
    if (from.scheme == "https" && to.scheme == "http") {
        error = "redirect refused: HTTPS must not downgrade to HTTP";
        return false;
    }
    if (lowerAscii(from.host) != lowerAscii(to.host)) {
        error = "redirect refused: cross-origin host is not trusted";
        return false;
    }
    if (from.scheme == to.scheme) {
        if (from.port != to.port) {
            error = "redirect refused: cross-origin port is not trusted";
            return false;
        }
        return true;
    }
    // The only scheme change allowed is an upgrade to HTTPS on the same host
    // and port (or the standard http:80 -> https:443 upgrade).
    if (from.scheme == "http" && to.scheme == "https") {
        if (from.port == to.port || (from.port == 80 && to.port == 443)) return true;
        error = "redirect refused: HTTPS upgrade changes port";
        return false;
    }
    error = "redirect refused by scheme policy";
    return false;
}

HttpResponse urlRefused(HttpError error, const std::string& why) {
    HttpResponse res;
    res.error = error;
    res.detail = media::redactText(why);
    return res;
}

#ifdef SILO_HAVE_LIBCURL

#include <curl/curl.h>

namespace {

struct ResponseSink {
    std::string body;
    std::size_t cap = 0;
    bool overflow = false;
};

std::size_t writeCb(char* data, std::size_t size, std::size_t count, void* user) {
    auto* sink = static_cast<ResponseSink*>(user);
    const std::size_t bytes = size * count;
    if (bytes > sink->cap - sink->body.size()) {
        sink->overflow = true;
        return 0; // abort: the response is larger than the caller allows
    }
    sink->body.append(data, bytes);
    return bytes;
}

int xferinfoCb(void* user, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
    return static_cast<const std::stop_token*>(user)->stop_requested() ? 1 : 0;
}

// One header line, or nothing when the value is empty or could split the
// request (a credential carrying CR/LF must not become a second header).
void addHeader(curl_slist** list, const char* name, const std::string& value) {
    if (value.empty() || value.find_first_of("\r\n") != std::string::npos) return;
    *list = curl_slist_append(*list, (std::string(name) + ": " + value).c_str());
}

HttpResponse cancelled() {
    HttpResponse res;
    res.error = HttpError::Cancelled;
    res.detail = "request cancelled";
    return res;
}

curl_slist* buildHeaders(const HttpRequest& request, const std::string& method,
                         const std::string& body) {
    curl_slist* headers = nullptr;
    addHeader(&headers, "Authorization", request.identity.bearerToken.empty()
                                              ? std::string()
                                              : "Bearer " + request.identity.bearerToken);
    addHeader(&headers, "X-Silo-Client", request.identity.client);
    addHeader(&headers, "X-Silo-Device-Id", request.identity.deviceId);
    addHeader(&headers, "X-Silo-Client-Version", request.identity.clientVersion);
    addHeader(&headers, "X-Silo-Device-Platform", request.identity.devicePlatform);
    addHeader(&headers, "X-Silo-Device-Name", request.identity.deviceName);
    // Caller headers (correlation ids etc.) are validated: a CR/LF would split
    // the request into a second header and is refused rather than sent.
    bool hasContentType = false;
    for (const auto& [name, value] : request.extraHeaders) {
        if (name.empty() || name.find_first_of(":\r\n") != std::string::npos) continue;
        if (value.find_first_of("\r\n") != std::string::npos) continue;
        if (name.size() == 12 &&
            std::equal(name.begin(), name.end(), "content-type",
                       [](char a, char b) {
                           return std::tolower(static_cast<unsigned char>(a)) ==
                                  std::tolower(static_cast<unsigned char>(b));
                       })) {
            hasContentType = true;
        }
        addHeader(&headers, name.c_str(), value);
    }
    addHeader(&headers, "X-Profile-Id", request.identity.profileId);
    addHeader(&headers, "Accept-Language", request.identity.acceptLanguage);
    if (!body.empty() && !hasContentType) {
        addHeader(&headers, "Content-Type", "application/json");
    }
    (void)method;
    return headers;
}

bool isRedirectStatus(long status) {
    return status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
}

// One persistent libcurl easy handle per thread keeps HTTP/1.1 keep-alive
// sockets, DNS cache, and TLS sessions alive across API and artwork requests.
// curl_easy_reset() clears all per-request options while preserving the
// connection pool.
struct ThreadCurlHandle {
    CURL* handle = nullptr;
    ~ThreadCurlHandle() {
        if (handle) curl_easy_cleanup(handle);
    }
    CURL* acquire() {
        if (!handle) {
            handle = curl_easy_init();
        } else {
            curl_easy_reset(handle);
        }
        return handle;
    }
};

CURL* acquireThreadCurl() {
    thread_local ThreadCurlHandle tls;
    return tls.acquire();
}

} // namespace

HttpResponse perform(const HttpRequest& request, const HttpLimits& limits, std::stop_token cancel) {
    if (cancel.stop_requested()) return cancelled();

    ParsedHttpUrl current;
    std::string urlError;
    if (!parseHttpUrl(request.url, current, urlError)) {
        return urlRefused(HttpError::InvalidUrl, "request URL refused: " + urlError);
    }

    static std::once_flag curlOnce;
    std::call_once(curlOnce, [] { curl_global_init(CURL_GLOBAL_DEFAULT); });

    std::string method = request.method;
    std::string body = request.body;
    std::string url = request.url;
    int redirects = 0;
    const auto started = std::chrono::steady_clock::now();
    const auto deadline = started + std::chrono::seconds(std::max(1L, limits.timeoutSeconds));

    for (;;) {
        if (cancel.stop_requested()) return cancelled();
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            HttpResponse res;
            res.error = HttpError::Timeout;
            res.detail = "request deadline exceeded";
            return res;
        }
        const auto remainingMs =
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        if (remainingMs <= 0) {
            HttpResponse res;
            res.error = HttpError::Timeout;
            res.detail = "request deadline exceeded";
            return res;
        }

        CURL* curl = acquireThreadCurl();
        if (curl == nullptr) {
            HttpResponse res;
            res.error = HttpError::Transport;
            res.detail = "curl_easy_init failed";
            return res;
        }
        curl_slist* headers = buildHeaders(request, method, body);
        ResponseSink sink;
        sink.cap = limits.maxResponseBytes;
        std::string errbuf(CURL_ERROR_SIZE, '\0');

        curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
        if (headers != nullptr) curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
        curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
        curl_easy_setopt(curl, CURLOPT_TCP_KEEPALIVE, 1L);
        curl_easy_setopt(curl, CURLOPT_TCP_KEEPIDLE, 30L);
        curl_easy_setopt(curl, CURLOPT_TCP_KEEPINTVL, 15L);
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, writeCb);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &sink);
        curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
        const long connectMs = std::min<long>(
            limits.connectTimeoutSeconds * 1000L, static_cast<long>(std::max<long long>(1, remainingMs)));
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, connectMs);
        curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, static_cast<long>(std::max<long long>(1, remainingMs)));
        // Redirects are resolved and validated in this loop, never by libcurl
        // auto-following an unchecked Location.
        curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
        curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 0L);
        // Still declare the exact protocol set per hop for defence in depth.
        const char* allowedProtocol = current.scheme == "https" ? "https" : "http";
#if LIBCURL_VERSION_NUM >= 0x075500
        curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, allowedProtocol);
        curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS_STR, allowedProtocol);
#else
        const long allowedMask =
            current.scheme == "https" ? (long)CURLPROTO_HTTPS : (long)CURLPROTO_HTTP;
        curl_easy_setopt(curl, CURLOPT_PROTOCOLS, allowedMask);
        curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS, allowedMask);
#endif
        // Verification stays on: a refused certificate is a failure to report,
        // never a transfer to downgrade.
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, xferinfoCb);
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &cancel);
        curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, errbuf.data());
        if (method == "POST" || ((method == "PUT" || method == "DELETE") && !body.empty())) {
            curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.c_str());
            curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, (long)body.size());
        }
        if (method != "GET" && method != "POST") {
            curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, method.c_str());
        }

        const CURLcode rc = curl_easy_perform(curl);

        long status = 0;
        char* contentType = nullptr;
        char* redirectUrl = nullptr;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
        curl_easy_getinfo(curl, CURLINFO_CONTENT_TYPE, &contentType);
        if (isRedirectStatus(status))
            curl_easy_getinfo(curl, CURLINFO_REDIRECT_URL, &redirectUrl);
        std::string target = redirectUrl != nullptr ? std::string(redirectUrl) : std::string();
        std::string responseType = contentType != nullptr ? std::string(contentType) : std::string();
        std::string responseBody = std::move(sink.body);
        const bool overflow = sink.overflow;
        curl_slist_free_all(headers);

        if (cancel.stop_requested() || rc == CURLE_ABORTED_BY_CALLBACK) return cancelled();
        if (overflow) {
            HttpResponse res;
            res.error = HttpError::TooLarge;
            res.detail = "response exceeded " + std::to_string(limits.maxResponseBytes) + " bytes";
            return res;
        }
        if (rc != CURLE_OK) {
            HttpResponse res;
            switch (rc) {
                case CURLE_OPERATION_TIMEDOUT: res.error = HttpError::Timeout; break;
                case CURLE_TOO_MANY_REDIRECTS: res.error = HttpError::TooManyRedirects; break;
                default: res.error = HttpError::Transport; break;
            }
            res.detail = media::redactText(errbuf.c_str());
            if (res.detail.empty()) res.detail = curl_easy_strerror(rc);
            return res;
        }

        if (isRedirectStatus(status)) {
            if (target.empty()) {
                return urlRefused(HttpError::UnsafeRedirect,
                                  "redirect refused: response carried no Location");
            }
            if (redirects >= limits.maxRedirects) {
                HttpResponse res;
                res.error = HttpError::TooManyRedirects;
                res.detail = "too many redirects";
                return res;
            }
            ParsedHttpUrl next;
            std::string parseError;
            if (!parseHttpUrl(target, next, parseError)) {
                return urlRefused(HttpError::UnsafeRedirect,
                                  "redirect refused: malformed Location (" + parseError + ")");
            }
            std::string policyError;
            if (!redirectTargetAllowed(current, next, policyError)) {
                return urlRefused(HttpError::UnsafeRedirect, policyError);
            }
            // 303 always becomes GET; 301/302 rewrite a non-GET/HEAD method to
            // GET, while 307/308 preserve the method and body.
            if (status == 303 || ((status == 301 || status == 302) && method != "GET" &&
                                  method != "HEAD")) {
                method = "GET";
                body.clear();
            }
            url = target;
            current = std::move(next);
            ++redirects;
            continue;
        }

        HttpResponse res;
        res.status = status;
        res.contentType = std::move(responseType);
        res.body = std::move(responseBody);
        if (res.status < 200 || res.status >= 300) {
            res.error = HttpError::Status;
            res.problem = familyFor(res.status);
            res.detail = media::redactText("HTTP " + std::to_string(res.status) + " " +
                                           problemFamilyName(res.problem));
            return res;
        }
        res.problem = ProblemFamily::None;
        return res;
    }
}

#else // !SILO_HAVE_LIBCURL

HttpResponse perform(const HttpRequest& request, const HttpLimits&, std::stop_token) {
    ParsedHttpUrl parsed;
    std::string urlError;
    if (!parseHttpUrl(request.url, parsed, urlError)) {
        return urlRefused(HttpError::InvalidUrl, "request URL refused: " + urlError);
    }
    HttpResponse res;
    res.error = HttpError::Transport;
    res.detail = "libcurl not linked (SILO_HAVE_LIBCURL)";
    return res;
}

#endif // SILO_HAVE_LIBCURL

} // namespace ether
