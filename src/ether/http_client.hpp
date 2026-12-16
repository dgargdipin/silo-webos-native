#pragma once

#include <cstddef>
#include <map>
#include <stop_token>
#include <string>

// Bounded, cancellable HTTP for the Ether contract (docs/ether/api.md).
// This layer moves bytes and classifies failures; it parses no JSON — that is
// ether/contract.hpp — and it never echoes a credential, query value or body
// into `detail` (every detail goes through media::redactText).
namespace ether {

// Exactly the headers docs/ether/api.md §2 documents. An empty field is not
// sent; nothing else is ever added, so no invented header reaches the server.
struct ClientIdentity {
    std::string bearerToken;    // Authorization: Bearer <token>
    std::string client;         // X-Silo-Client
    std::string deviceId;       // X-Silo-Device-Id
    std::string clientVersion;  // X-Silo-Client-Version
    std::string devicePlatform; // X-Silo-Device-Platform
    std::string profileId;      // X-Profile-Id
    std::string acceptLanguage; // Accept-Language
    std::string deviceName;     // X-Silo-Device-Name
};

enum class HttpError {
    Ok,
    Cancelled,        // the caller's stop_token fired
    Timeout,          // connect or whole-request deadline
    TooLarge,         // body exceeded the limit; the truncated body is dropped
    TooManyRedirects,
    Transport,        // DNS/TCP/TLS failure, or a build without libcurl
    Status,           // the server answered non-2xx; branch on `problem`
    InvalidUrl,       // malformed URL or unsupported scheme/userinfo
    UnsafeRedirect,   // downgrade, cross-origin or malformed redirect
};

// The two response families of docs/ether/api.md §8, keyed by status so a
// caller can act (retry, re-read capabilities, sign out) without reading the
// body. `Unexpected` means the status has no contract meaning.
enum class ProblemFamily {
    None,
    BadRequest,   // 400: missing/invalid field
    Unauthorized, // 401: credential, device id or device grant
    Forbidden,    // 403: profile mismatch
    NotFound,     // 404: unknown item or source offer
    Conflict,     // 409: installation_changed / progress conflict
    Unplayable,   // 422: no original delivery or unavailable track/source
    RateLimited,  // 429: login rate limit
    ServerError,  // 500: encode_failed
    Unavailable,  // 503: retry later, do not sign out
    Unexpected,
};

const char* httpErrorName(HttpError error);
const char* problemFamilyName(ProblemFamily family);

struct HttpLimits {
    long connectTimeoutSeconds = 5;
    long timeoutSeconds = 20;
    std::size_t maxResponseBytes = 4u * 1024 * 1024;
    long maxRedirects = 5;
};

struct HttpRequest {
    std::string method = "GET"; // GET, POST, DELETE
    std::string url;            // absolute http(s); media may carry ?token=
    std::string body;           // JSON for POST; empty otherwise
    ClientIdentity identity;
    // Extra request headers (e.g. a caller correlation id). Values containing
    // CR/LF are dropped by the client, never split into new headers.
    std::map<std::string, std::string> extraHeaders;
    // Cancels an in-flight transfer when the caller's request is superseded.
    // The transport decides whether it can honour it; a result after it is
    // still ignored by the caller's generation check.
    std::stop_token cancel;
};

struct HttpResponse {
    HttpError error = HttpError::Ok;
    long status = 0;
    ProblemFamily problem = ProblemFamily::None;
    std::string contentType;
    std::string body;   // response bytes, for ether::parse* on the caller's side
    std::string detail; // redacted reason; empty when error == Ok

    bool ok() const { return error == HttpError::Ok; }
};

// Parsed absolute http(s) URL used by the redirect policy. `port` is the
// effective port (default 80/443); `pathAndQuery` excludes any fragment.
struct ParsedHttpUrl {
    std::string scheme; // lowercase "http" or "https"
    std::string host;   // lowercase host without brackets
    int port = 0;       // effective port
    std::string pathAndQuery;
};

// Refuses malformed URLs, unsafe schemes and userinfo. Callers validate the
// initial request URL; redirects also go through redirectTargetAllowed().
bool parseHttpUrl(const std::string& url, ParsedHttpUrl& out, std::string& error);

// Strict redirect policy: only the same host is ever followed, HTTPS never
// downgrades to HTTP, and the sole cross-scheme hop allowed is HTTP -> HTTPS
// to the same host on the same port (or the default 80 -> 443 upgrade). All
// cross-origin redirects are refused, so Authorization and custom headers can
// never be forwarded to another origin.
bool redirectTargetAllowed(const ParsedHttpUrl& from, const ParsedHttpUrl& to,
                           std::string& error);

// Blocking. `cancel` may be triggered from any thread through its stop_source;
// an in-flight transfer then ends within about a second. TLS certificate
// verification is never disabled; redirects are followed manually under the
// policy above, and only http/https URLs are sent.
HttpResponse perform(const HttpRequest& request, const HttpLimits& limits = {}, std::stop_token cancel = {});

} // namespace ether
