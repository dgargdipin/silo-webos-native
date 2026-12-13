#include "ether/session.hpp"

#include <cctype>
#include <utility>

namespace ether {
namespace {

constexpr const char* kCapabilitiesPath = "/api/v2/playback/capabilities";

std::string lowerAscii(std::string text) {
    for (char& c : text) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return text;
}

bool isSpace(char c) { return std::isspace(static_cast<unsigned char>(c)) != 0; }

std::string trim(std::string_view text) {
    std::size_t begin = 0;
    std::size_t end = text.size();
    while (begin < end && isSpace(text[begin])) ++begin;
    while (end > begin && isSpace(text[end - 1])) --end;
    return std::string(text.substr(begin, end - begin));
}

// §8: a refusal may be a problem document or plain text; keep whichever the
// server actually sent so the reason quotes it verbatim.
std::string refusalSuffix(const HttpResponse& response) {
    const Parsed<ApiProblem> problem = parseApiProblem(response.body);
    if (problem.ok() && !problem.value.detail.empty()) {
        return ": " + problem.value.detail;
    }
    if (!response.body.empty() && response.body.find_first_of("{<") == std::string::npos &&
        response.body.size() <= 200) {
        return ": " + trim(response.body);
    }
    return {};
}

} // namespace

const char* sessionStateName(SessionState state) {
    switch (state) {
        case SessionState::Unconfigured: return "Unconfigured";
        case SessionState::Configured: return "Configured";
        case SessionState::Authenticated: return "Authenticated";
        case SessionState::Expired: return "Expired";
        case SessionState::Failed: return "Failed";
    }
    return "Failed";
}

SettingsCheck checkSettings(const EtherSettings& settings) {
    SettingsCheck out;
    const std::string url = trim(settings.baseUrl);
    if (url.empty()) {
        out.reason = "base URL is empty";
        return out;
    }
    const auto schemeEnd = url.find("://");
    if (schemeEnd == std::string::npos) {
        out.reason = "base URL has no scheme; expected http:// or https://";
        return out;
    }
    const std::string scheme = lowerAscii(url.substr(0, schemeEnd));
    if (scheme != "http" && scheme != "https") {
        out.reason = "unsupported scheme \"" + url.substr(0, schemeEnd) +
                     "\"; Ether is reached over http or https";
        return out;
    }
    const std::string rest = url.substr(schemeEnd + 3);
    const auto authorityEnd = rest.find_first_of("/?#");
    const std::string authority = rest.substr(0, authorityEnd);
    if (authority.empty()) {
        out.reason = "base URL has no host";
        return out;
    }
    if (authority.find('@') != std::string::npos) {
        out.reason = "base URL carries userinfo; this contract authenticates with a bearer token";
        return out;
    }
    std::string prefix;
    if (authorityEnd != std::string::npos) {
        prefix = rest.substr(authorityEnd);
        if (prefix.find_first_of("?#") != std::string::npos) {
            out.reason = "base URL has a query or fragment; only an origin plus an optional path prefix is allowed";
            return out;
        }
        while (!prefix.empty() && prefix.back() == '/') {
            prefix.pop_back();
        }
    }
    out.normalizedBaseUrl = scheme + "://" + authority + prefix;
    out.ok = true;
    return out;
}

nlohmann::json settingsToJson(const EtherSettings& settings) {
    // The one place the credential is written; the state worker owns the file.
    return nlohmann::json{
        {"base_url", settings.baseUrl},
        {"token", settings.token},
        {"profile_id", settings.profileId},
        {"client", settings.clientName},
        {"client_version", settings.clientVersion},
        {"device_id", settings.deviceId},
        {"device_name", settings.deviceName},
        {"device_platform", settings.devicePlatform},
        {"language", settings.language},
    };
}

SettingsLoad settingsFromJson(const nlohmann::json& document) {
    struct Field {
        const char* name;
        std::string EtherSettings::* member;
    };
    static const Field fields[] = {
        {"base_url", &EtherSettings::baseUrl},
        {"token", &EtherSettings::token},
        {"profile_id", &EtherSettings::profileId},
        {"client", &EtherSettings::clientName},
        {"client_version", &EtherSettings::clientVersion},
        {"device_id", &EtherSettings::deviceId},
        {"device_name", &EtherSettings::deviceName},
        {"device_platform", &EtherSettings::devicePlatform},
        {"language", &EtherSettings::language},
    };
    SettingsLoad out;
    if (!document.is_object()) {
        out.reason = "settings document is not a JSON object";
        return out;
    }
    for (const Field& field : fields) {
        const auto it = document.find(field.name);
        if (it == document.end()) {
            continue;
        }
        if (!it->is_string()) {
            out.reason = std::string("\"") + field.name + "\" is not a string";
            return out;
        }
        out.settings.*field.member = it->get<std::string>();
    }
    out.ok = true;
    return out;
}

EtherSession::EtherSession(Transport transport, EtherSettings settings)
    : transport_(std::move(transport)) {
    applySettings(settings);
}

void EtherSession::applySettings(const EtherSettings& settings) {
    settings_ = settings;
    base_.clear();
    capabilities_ = {};
    const SettingsCheck check = checkSettings(settings);
    if (!check.ok) {
        setStatus(SessionState::Unconfigured, check.reason);
        return;
    }
    base_ = check.normalizedBaseUrl;
    setStatus(SessionState::Configured);
}

bool EtherSession::refreshCapabilities() {
    capabilities_ = {};
    if (base_.empty()) {
        // Keep the settings refusal as the reason; it is the actual cause.
        setStatus(SessionState::Unconfigured, status_.reason);
        return false;
    }
    if (settings_.token.empty()) {
        setStatus(SessionState::Failed,
                  "no bearer token: the capabilities route needs a viewer credential");
        return false;
    }
    const HttpResponse response = getJson(kCapabilitiesPath);
    // Astra 2026-12-13 P1: the real client reports a non-2xx as
    // HttpError::Status with the status still set, so 401 has to be classified
    // before the generic transport branch or Expired is missed.
    if (response.status == 401) {
        setStatus(SessionState::Expired,
                  "capabilities answered HTTP 401 (credential rejected, or the viewer has no "
                  "wire profile id); sign in again");
        return false;
    }
    if (response.error != HttpError::Ok) {
        setStatus(SessionState::Failed,
                  std::string("capabilities request failed: ") + httpErrorName(response.error) +
                      (response.detail.empty() ? std::string() : ": " + response.detail));
        return false;
    }
    if (response.status != 200) {
        setStatus(SessionState::Failed,
                  "capabilities answered HTTP " + std::to_string(response.status) +
                      refusalSuffix(response));
        return false;
    }
    const Parsed<PlaybackCapabilities> parsed = parsePlaybackCapabilities(response.body);
    if (!parsed.ok()) {
        setStatus(SessionState::Failed,
                  std::string("capabilities document refused: ") + contractErrorName(parsed.error) +
                      ": " + parsed.detail);
        return false;
    }
    capabilities_ = parsed.value;
    if (!capabilities_.allowed) {
        setStatus(SessionState::Failed,
                  "server reports playback state \"" + capabilities_.state + "\" (allowed=false)");
        return false;
    }
    setStatus(SessionState::Authenticated);
    return true;
}

HttpResponse EtherSession::getJson(const std::string& path,
                                   const std::map<std::string, std::string>& headers) {
    HttpResponse failed;
    failed.error = HttpError::Transport;
    if (path.empty() || path.front() != '/') {
        failed.detail = "Ether route must be a server-relative path beginning with '/': " + redacted(path);
        return failed;
    }
    if (base_.empty()) {
        failed.detail = "no base URL configured";
        return failed;
    }
    if (!transport_) {
        failed.detail = "no transport injected";
        return failed;
    }
    // The documented headers are expressed on the shared request identity; the
    // extra per-call headers ride along as a JSON body-free GET only.
    HttpRequest request;
    request.method = "GET";
    request.url = base_ + path;
    request.identity = identity();
    request.extraHeaders = headers; // validated by the transport (no CRLF injection)
    HttpResponse response = transport_(request);
    // A dead credential is session state whichever error shape and route
    // reported it (§8).
    if (response.status == 401) {
        setStatus(SessionState::Expired, "HTTP 401 from " + redacted(path) + ": credential rejected");
    }
    if (response.error != HttpError::Ok) {
        response.detail = redacted(response.detail);
    }
    return response;
}

std::string EtherSession::redacted(std::string_view text) const {
    std::string out(text);
    // Advance past each replacement so a short token cannot match inside "***".
    std::size_t at = 0;
    while (!settings_.token.empty()) {
        at = out.find(settings_.token, at);
        if (at == std::string::npos) {
            break;
        }
        out.replace(at, settings_.token.size(), "***");
        at += 3;
    }
    // ?token= is the one place §2 lets a credential travel in the URL.
    for (std::size_t at = out.find("token="); at != std::string::npos;
         at = out.find("token=", at)) {
        at += 6;
        const std::size_t end = out.find_first_of("&#", at);
        out.replace(at, end == std::string::npos ? std::string::npos : end - at, "***");
    }
    return out;
}

std::string EtherSession::description() const {
    std::string out = "Ether ";
    out += base_.empty() ? std::string("(no base URL)") : redacted(base_);
    out += " state=";
    out += sessionStateName(status_.state);
    return out;
}

void EtherSession::setStatus(SessionState state, std::string reason) {
    status_.state = state;
    status_.reason = reason.empty() ? std::string() : redacted(reason);
}

std::map<std::string, std::string> EtherSession::documentedHeaders() const {
    std::map<std::string, std::string> headers;
    if (!settings_.token.empty()) {
        headers["Authorization"] = "Bearer " + settings_.token; // exactly "Bearer <credential>" (§2)
    }
    if (!settings_.profileId.empty()) {
        headers["X-Profile-Id"] = settings_.profileId;
    }
    if (!settings_.clientName.empty()) {
        headers["X-Silo-Client"] = settings_.clientName;
    }
    if (!settings_.clientVersion.empty()) {
        headers["X-Silo-Client-Version"] = settings_.clientVersion;
    }
    if (!settings_.deviceId.empty()) {
        headers["X-Silo-Device-Id"] = settings_.deviceId;
    }
    if (!settings_.deviceName.empty()) {
        headers["X-Silo-Device-Name"] = settings_.deviceName;
    }
    if (!settings_.devicePlatform.empty()) {
        headers["X-Silo-Device-Platform"] = settings_.devicePlatform;
    }
    if (!settings_.language.empty()) {
        headers["Accept-Language"] = settings_.language;
    }
    return headers;
}

ClientIdentity EtherSession::identity() const {
    // One place maps the owner's settings onto the documented wire headers.
    ClientIdentity id;
    id.bearerToken = settings_.token; // the transport renders "Bearer <token>"
    id.profileId = settings_.profileId;
    id.client = settings_.clientName;
    id.clientVersion = settings_.clientVersion;
    id.deviceId = settings_.deviceId;
    id.deviceName = settings_.deviceName;
    id.devicePlatform = settings_.devicePlatform;
    id.acceptLanguage = settings_.language;
    return id;
}

} // namespace ether
