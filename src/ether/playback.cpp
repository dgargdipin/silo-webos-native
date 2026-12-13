#include "ether/playback.hpp"

#include <cmath>
#include <string_view>
#include <utility>

#include <nlohmann/json.hpp>

#include "media/redact.hpp"

namespace ether {
namespace {

using json = nlohmann::json;

constexpr const char* kStartPath = "/api/v2/playback/start"; // §6.1
constexpr std::string_view kStreamPrefix = "/api/v2/stream/"; // §6.2

OriginalPlayback refuse(const EtherSession& session, PlaybackKind kind, std::string reason) {
    OriginalPlayback out;
    out.kind = kind;
    // A refusal reason may quote a URL the server sent: redact before it can
    // reach a log or the UI (T9).
    out.reason = session.redacted(media::redactText(reason));
    return out;
}

// §2: exactly the device identity headers the Silo surface reads. Mirrors
// EtherSession's private set; this lane may not change session.*.
ClientIdentity identityFrom(const EtherSettings& settings) {
    ClientIdentity identity;
    identity.bearerToken = settings.token;
    identity.client = settings.clientName;
    identity.deviceId = settings.deviceId;
    identity.clientVersion = settings.clientVersion;
    identity.devicePlatform = settings.devicePlatform;
    identity.profileId = settings.profileId;
    identity.acceptLanguage = settings.language;
    identity.deviceName = settings.deviceName;
    return identity;
}

// The documented request body (§6.1). Only original_http is enabled and hls is
// omitted, which is what §6.1 asks of a client that wants the original bytes:
// the server must not plan remux or transcode work for this attempt.
std::string startBody(const PlaybackStart& start, const PlaybackCapabilities& capabilities) {
    json body{
        {"protocol_version", 3},
        {"installation_id", capabilities.installationId},
        {"playback_attempt_id", start.attemptId},
        {"start_position", start.startPositionSeconds},
        {"file_id", start.fileId},
        {"client_playback_context",
         {{"deliveries",
           {{"original_http", {{"enabled", true}, {"supported_on_device", true}}}}}}},
    };
    return body.dump();
}

// §6.3 reports the source-offer ids as strings; an integer is read as the same
// number rather than refused.
std::optional<std::string> idOf(const json& object, const char* name) {
    const auto it = object.find(name);
    if (it == object.end()) {
        return std::nullopt;
    }
    if (it->is_string()) {
        return it->get<std::string>();
    }
    if (it->is_number_integer()) {
        return std::to_string(it->get<long long>());
    }
    return std::nullopt;
}

// The session segment of "/api/v2/stream/{session}", without a query or
// fragment (the media route may carry ?token=, §2).
std::string streamSession(std::string_view url) {
    if (url.substr(0, kStreamPrefix.size()) != kStreamPrefix) {
        return {};
    }
    std::string_view rest = url.substr(kStreamPrefix.size());
    rest = rest.substr(0, rest.find_first_of("?#"));
    if (rest.empty() || rest.find('/') != std::string_view::npos) {
        return {};
    }
    return std::string(rest);
}

std::string lowerAscii(std::string text) {
    for (char& c : text) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return text;
}

// Header names are case-insensitive; the plan sends X-Silo-Device-Id.
std::string headerValue(const std::map<std::string, std::string>& headers, const std::string& name) {
    const std::string wanted = lowerAscii(name);
    for (const auto& [key, value] : headers) {
        if (lowerAscii(key) == wanted) {
            return value;
        }
    }
    return {};
}

} // namespace

const char* playbackKindName(PlaybackKind kind) {
    switch (kind) {
        case PlaybackKind::Playable: return "Playable";
        case PlaybackKind::Unavailable: return "Unavailable";
        case PlaybackKind::IdentityMismatch: return "IdentityMismatch";
        case PlaybackKind::Malformed: return "Malformed";
        case PlaybackKind::Expired: return "Expired";
        case PlaybackKind::Retryable: return "Retryable";
    }
    return "Malformed";
}

EtherPlaybackResolver::EtherPlaybackResolver(Transport transport, const EtherSession& session)
    : transport_(std::move(transport)), session_(session) {}

OriginalPlayback EtherPlaybackResolver::resolveOriginal(const PlaybackStart& start) const {
    const EtherSettings& settings = session_.settings();
    const SettingsCheck checked = checkSettings(settings);
    if (!checked.ok) {
        return refuse(session_, PlaybackKind::Malformed, "Ether settings are refused: " + checked.reason);
    }
    if (settings.token.empty() || settings.deviceId.empty()) {
        return refuse(session_, PlaybackKind::Malformed,
                      "playback/start is device-authenticated (§6.1): a bearer token and "
                      "X-Silo-Device-Id are required");
    }
    const PlaybackCapabilities& capabilities = session_.capabilities();
    if (capabilities.installationId.empty()) {
        // §6.1 hard-requires the echoed installation_id, which only the §4
        // handshake supplies.
        return refuse(session_, PlaybackKind::Malformed,
                      "no negotiated installation_id: refresh playback capabilities first (§4)");
    }
    if (start.fileId.empty()) {
        return refuse(session_, PlaybackKind::Malformed, "no file_id requested");
    }
    if (start.attemptId.empty()) {
        return refuse(session_, PlaybackKind::Malformed,
                      "playback_attempt_id is required and becomes the plan's PlaybackID (§6.1)");
    }
    if (!std::isfinite(start.startPositionSeconds) || start.startPositionSeconds < 0) {
        return refuse(session_, PlaybackKind::Malformed,
                      "start_position must be a finite number >= 0 seconds (§6.1)");
    }
    if (!transport_) {
        return refuse(session_, PlaybackKind::Malformed, "no transport injected");
    }

    HttpRequest request;
    request.method = "POST";
    request.url = checked.normalizedBaseUrl + kStartPath; // the deployment prefix is kept (§1)
    request.body = startBody(start, capabilities);
    request.identity = identityFrom(settings);

    const HttpResponse response = transport_(request);
    // The real client reports a non-2xx as HttpError::Status, a fake may answer
    // Ok with the status: both must be classified by status, never by message.
    if (response.error != HttpError::Ok && response.error != HttpError::Status) {
        return refuse(session_, PlaybackKind::Retryable,
                      std::string("playback/start got no answer: ") + httpErrorName(response.error) +
                          (response.detail.empty() ? std::string() : ": " + response.detail));
    }
    switch (response.status) {
        case 200: // §6.3: a non-playable outcome is answered 200 with no plan
        case 201: // §6.3: a plan
            break;
        case 401:
            return refuse(session_, PlaybackKind::Expired,
                          "playback/start answered HTTP 401: the credential or device grant was "
                          "refused, renew it before asking again (§8)");
        case 403:
            return refuse(session_, PlaybackKind::Malformed,
                          "playback/start answered HTTP 403: profile_id does not match the token's "
                          "viewer (§8)");
        case 404:
            return refuse(session_, PlaybackKind::Unavailable,
                          "playback/start answered HTTP 404: unknown item or expired source offer (§8)");
        case 409:
            return refuse(session_, PlaybackKind::Retryable,
                          "playback/start answered HTTP 409: installation changed, re-read "
                          "capabilities and retry once (§10.3)");
        case 422:
            return refuse(session_, PlaybackKind::Unavailable,
                          "playback/start answered HTTP 422: the server has no playable original "
                          "route for this request (§8)");
        default:
            return refuse(session_,
                          response.status >= 500 ? PlaybackKind::Retryable : PlaybackKind::Malformed,
                          "playback/start answered HTTP " + std::to_string(response.status) +
                              (response.status >= 500 ? " (retry later, do not sign out)"
                                                      : " (request refused)"));
    }

    // Parse once: the identity fields §6.3 echoes are not on PlaybackPlan, and
    // a non-playable outcome must be read before the plan parser calls the
    // missing plan a malformed document.
    const json document = json::parse(response.body, nullptr, false);
    // §6.3: "adaptation_unavailable" and any other outcome is the server saying
    // it has no original route — not a plan, and not a substitute either.
    if (!document.is_discarded() && document.is_object() && document.contains("outcome") &&
        document.at("outcome").is_string() &&
        document.at("outcome").get<std::string>() != "playable") {
        std::string serverReason;
        if (const auto terminal = document.find("terminal");
            terminal != document.end() && terminal->is_object()) {
            const auto reasonField = terminal->find("reason");
            if (reasonField != terminal->end() && reasonField->is_string()) {
                serverReason = reasonField->get<std::string>();
            }
        }
        return refuse(session_, PlaybackKind::Unavailable,
                      "the server answered outcome \"" + document.at("outcome").get<std::string>() +
                          "\"" + (serverReason.empty() ? std::string() : ": " + serverReason) +
                          ": there is no original route for this request (§6.3)");
    }

    const Parsed<PlaybackPlan> parsed = parseOriginalPlaybackPlan(response.body);
    if (!parsed.ok()) {
        // A remux/transcode/non-playable outcome is the server's own refusal of
        // original delivery: keep its reason and offer no alternative (§6.2).
        const PlaybackKind kind = parsed.error == ContractError::NotOriginalQuality
                                      ? PlaybackKind::Unavailable
                                      : PlaybackKind::Malformed;
        return refuse(session_, kind,
                      std::string("playback plan refused: ") + contractErrorName(parsed.error) + ": " +
                          parsed.detail);
    }
    const PlaybackPlan& plan = parsed.value;

    // Astra P0 (2026-12-13): a matching delivery and protocol alone authorized a
    // plan that belonged to another file or session. Every identity the server
    // echoed must agree with this request. shortcut: these fields are read from
    // the body here because contract.hpp's PlaybackPlan has no member for them;
    // move them into contract when that lane reopens it.
    if (document.is_discarded() || !document.is_object() || !document.contains("playback_plan") ||
        !document.at("playback_plan").is_object()) {
        return refuse(session_, PlaybackKind::Malformed, "the accepted plan is not a JSON object");
    }
    const json& planDocument = document.at("playback_plan");

    const std::optional<std::string> requestedId = idOf(planDocument, "requested_media_file_id");
    const std::optional<std::string> effectiveId = idOf(planDocument, "effective_media_file_id");
    if (!requestedId || !effectiveId) {
        return refuse(session_, PlaybackKind::Malformed,
                      "the plan does not echo requested_media_file_id and "
                      "effective_media_file_id (§6.3)");
    }
    if (*requestedId != start.fileId || *effectiveId != start.fileId) {
        return refuse(session_, PlaybackKind::IdentityMismatch,
                      "asked for file \"" + start.fileId + "\" but the plan reports requested \"" +
                          *requestedId + "\" and effective \"" + *effectiveId +
                          "\": the server substituted another media file");
    }
    if (const auto source = planDocument.find("source");
        source != planDocument.end() && source->is_object()) {
        if (const std::optional<std::string> sourceId = idOf(*source, "media_file_id");
            sourceId && *sourceId != start.fileId) {
            return refuse(session_, PlaybackKind::IdentityMismatch,
                          "the plan delivers source file \"" + *sourceId + "\" but file \"" +
                              start.fileId + "\" was asked for");
        }
    }

    const auto nestedVersion = planDocument.find("protocol_version");
    if (nestedVersion == planDocument.end() || !nestedVersion->is_number_integer()) {
        return refuse(session_, PlaybackKind::Malformed,
                      "the nested playback_plan carries no protocol_version (§6.3)");
    }
    if (nestedVersion->get<int>() != 3 || plan.protocolVersion != 3) {
        return refuse(session_, PlaybackKind::Malformed,
                      "nested playback_plan.protocol_version is " +
                          std::to_string(nestedVersion->get<int>()) + " and the plan's is " +
                          std::to_string(plan.protocolVersion) + ", not 3 (§6.1)");
    }

    // §6.2: the stream URL is the session that owns the bytes this plan
    // describes, so a URL for another session is a different media file.
    const std::string urlSession = streamSession(plan.stream.url);
    const std::string shownUrl = session_.redacted(media::redactUri(plan.stream.url));
    if (urlSession.empty()) {
        return refuse(session_, PlaybackKind::Malformed,
                      "the stream URL is not a single /api/v2/stream/{session} path: " + shownUrl);
    }
    if (urlSession != plan.sessionId) {
        return refuse(session_, PlaybackKind::IdentityMismatch,
                      "the stream URL belongs to session " + urlSession + " but the plan session is " +
                          plan.sessionId);
    }

    // §6.3: every media request carries X-Silo-Device-Id, and §2 makes it this
    // device's id — otherwise the bytes belong to another device's session.
    const std::string deviceHeader = headerValue(plan.stream.headers, "X-Silo-Device-Id");
    if (deviceHeader.empty()) {
        return refuse(session_, PlaybackKind::Malformed,
                      "the plan carries no stream X-Silo-Device-Id header (§6.3)");
    }
    if (deviceHeader != settings.deviceId) {
        return refuse(session_, PlaybackKind::IdentityMismatch,
                      "the stream is bound to device \"" + deviceHeader + "\", not this device");
    }

    OriginalPlayback out;
    out.kind = PlaybackKind::Playable;
    // §9: stream.url is server-relative, so the player needs the base URL added.
    out.rawUri = checked.normalizedBaseUrl + plan.stream.url;
    out.uri = session_.redacted(media::redactUri(out.rawUri));
    out.sessionId = plan.sessionId;
    out.headersForStream = plan.stream.headers;
    // §9: no endpoint states an expiry for the original bytes, so none is claimed.
    out.expiresAt = std::nullopt;
    // Astra 2026-12-13: Ether may fail over to another release and the echoed
    // ids do not prove which one was served, so no concrete binding is claimed.
    out.releaseBinding = std::nullopt;
    return out;
}

} // namespace ether
