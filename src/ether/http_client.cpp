#include "ether/http_client.hpp"

#include <algorithm>
#include <cctype>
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

} // namespace

HttpResponse perform(const HttpRequest& request, const HttpLimits& limits, std::stop_token cancel) {
    if (cancel.stop_requested()) return cancelled();

    static std::once_flag curlOnce;
    std::call_once(curlOnce, [] { curl_global_init(CURL_GLOBAL_DEFAULT); });

    CURL* curl = curl_easy_init();
    if (curl == nullptr) {
        HttpResponse res;
        res.error = HttpError::Transport;
        res.detail = "curl_easy_init failed";
        return res;
    }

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
    if (!request.body.empty() && !hasContentType) {
        addHeader(&headers, "Content-Type", "application/json");
    }

    ResponseSink sink;
    sink.cap = limits.maxResponseBytes;
    std::string errbuf(CURL_ERROR_SIZE, '\0');

    curl_easy_setopt(curl, CURLOPT_URL, request.url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, writeCb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &sink);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, limits.connectTimeoutSeconds);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, limits.timeoutSeconds);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, limits.maxRedirects);
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS, (long)(CURLPROTO_HTTP | CURLPROTO_HTTPS));
    curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS, (long)(CURLPROTO_HTTP | CURLPROTO_HTTPS));
    // Verification stays on: a refused certificate is a failure to report,
    // never a transfer to downgrade.
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, xferinfoCb);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &cancel);
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, errbuf.data());
    if (request.method == "POST") {
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, request.body.c_str());
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, (long)request.body.size());
    } else if (request.method != "GET") {
        curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, request.method.c_str());
    }

    const CURLcode rc = curl_easy_perform(curl);

    HttpResponse res;
    char* contentType = nullptr;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &res.status);
    curl_easy_getinfo(curl, CURLINFO_CONTENT_TYPE, &contentType);
    if (contentType != nullptr) res.contentType = contentType;
    res.body = std::move(sink.body);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);

    if (cancel.stop_requested() || rc == CURLE_ABORTED_BY_CALLBACK) return cancelled();
    if (sink.overflow) {
        res.body.clear();
        res.error = HttpError::TooLarge;
        res.detail = "response exceeded " + std::to_string(limits.maxResponseBytes) + " bytes";
        return res;
    }
    if (rc != CURLE_OK) {
        switch (rc) {
            case CURLE_OPERATION_TIMEDOUT: res.error = HttpError::Timeout; break;
            case CURLE_TOO_MANY_REDIRECTS: res.error = HttpError::TooManyRedirects; break;
            default: res.error = HttpError::Transport; break;
        }
        res.detail = media::redactText(errbuf.c_str());
        if (res.detail.empty()) res.detail = curl_easy_strerror(rc);
        res.body.clear();
        return res;
    }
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

#else // !SILO_HAVE_LIBCURL

HttpResponse perform(const HttpRequest&, const HttpLimits&, std::stop_token) {
    HttpResponse res;
    res.error = HttpError::Transport;
    res.detail = "libcurl not linked (SILO_HAVE_LIBCURL)";
    return res;
}

#endif // SILO_HAVE_LIBCURL

} // namespace ether
