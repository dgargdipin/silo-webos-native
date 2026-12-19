#include "ether/playback.hpp"

#include <cmath>
#include <string_view>
#include <utility>

#include <nlohmann/json.hpp>

#include "media/redact.hpp"

namespace ether {
namespace {

using json = nlohmann::json;

constexpr const char* kStartPath = "/api/v2/playback/start";  // §6.1
constexpr const char* kSessionPath = "/api/v2/playback/";     // §7: DELETE {session}
constexpr std::string_view kStreamPrefix = "/api/v2/stream/"; // §6.2

OriginalPlayback refuse(const EtherSession& session, PlaybackKind kind, std::string reason) {
    OriginalPlayback out;
    out.kind = kind;
    // A refusal reason may quote anything the server sent: redact before it can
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

// §7: DELETE /api/v2/playback/{session} terminates a session this client
// started. A plan this client will not play must not leave that session alive.
// The answer is reported verbatim: "confirmed stopped" is the only claim of
// success, and it is still not a playback claim.
// shortcut: the stop body is sent as documented; ether/http_client.cpp must
// forward it (ET lane owns DELETE body handling).
std::string stopSession(const Transport& transport, const std::string& baseUrl,
                        const ClientIdentity& identity, const std::string& sessionId,
                        const std::string& stopId, const PlaybackCapabilities& capabilities) {
    HttpRequest request;
    request.method = "DELETE";
    request.url = baseUrl + kSessionPath + sessionId;
    // §7 requires installation_id and stop_id; the attempt id is this client's
    // one stop key for the attempt, so a repeated stop is the same stop.
    request.body = json{{"installation_id", capabilities.installationId}, {"stop_id", stopId}}.dump();
    request.identity = identity;

    const HttpResponse response = transport(request);
    if (response.error != HttpError::Ok && response.error != HttpError::Status) {
        return std::string("playback/stop got no answer: ") + httpErrorName(response.error) +
               (response.detail.empty() ? std::string() : ": " + response.detail);
    }
    if (response.status != 200) {
        return "playback/stop answered HTTP " + std::to_string(response.status) + ": not stopped";
    }
    const Parsed<ProgressAck> ack = parseProgressAck(response.body);
    if (!ack.ok()) {
        return "playback/stop answered HTTP 200 with a document this client cannot read: not stopped";
    }
    if (ack.value.outcome != "stopped") {
        return "playback/stop answered outcome \"" + ack.value.outcome + "\": not stopped";
    }
    if (ack.value.stopId != stopId) return "playback/stop returned a different stop id: not stopped";
    return "playback/stop confirmed stopped";
}

} // namespace

const char* playbackKindName(PlaybackKind kind) {
    switch (kind) {
        case PlaybackKind::Unverified: return "Unverified";
        case PlaybackKind::Unavailable: return "Unavailable";
        case PlaybackKind::IdentityMismatch: return "IdentityMismatch";
        case PlaybackKind::Malformed: return "Malformed";
        case PlaybackKind::Expired: return "Expired";
        case PlaybackKind::Retryable: return "Retryable";
    }
    return "Malformed";
}

EtherPlaybackResolver::EtherPlaybackResolver(Transport transport, EtherSession& session)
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
    const SessionStatus& status = session_.status();
    if (status.state == SessionState::Expired) {
        return refuse(session_, PlaybackKind::Expired,
                      "the Ether credential is expired" +
                          (status.reason.empty() ? std::string() : ": " + status.reason) +
                          "; sign in again before resolving playback (§8)");
    }
    if (status.state != SessionState::Authenticated || !capabilities.allowed ||
        capabilities.installationId.empty()) {
        // §6.1 hard-requires the echoed installation_id, which only an allowed
        // §4 handshake supplies: a plan from a denied or failed handshake is a
        // plan this device may not start.
        return refuse(session_, PlaybackKind::Malformed,
                      "playback capabilities are not established (allowed=false or a §4 handshake "
                      "that failed); re-read capabilities before resolving playback" +
                          (status.reason.empty() ? std::string() : ": " + status.reason));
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
        case 200: // §6.3: an outcome that is not playable, and no plan
        case 201: // §6.3: a plan
            break;
        case 401:
            session_.expire();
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

    const json document = json::parse(response.body, nullptr, false);
    const bool documentIsObject = !document.is_discarded() && document.is_object();
    const std::optional<std::string> outcome =
        documentIsObject && document.contains("outcome") && document.at("outcome").is_string()
            ? std::optional<std::string>(document.at("outcome").get<std::string>())
            : std::nullopt;

    // §6.3 answers a plan with 201 only; a 200 states a terminal outcome and
    // carries no playback_plan. A "playable" shape behind a 200 is not a plan.
    if (response.status == 200) {
        if (!outcome || *outcome == "playable" ||
            (documentIsObject && document.contains("playback_plan"))) {
            return refuse(session_, PlaybackKind::Malformed,
                          "playback/start answered HTTP 200 without the documented terminal "
                          "outcome: a playback plan is answered 201 only (§6.3)");
        }
    }
    // §6.3: "adaptation_unavailable" and any other outcome is the server saying
    // it has no original route — not a plan, and not a substitute either.
    if (outcome && *outcome != "playable") {
        std::string serverReason;
        if (const auto terminal = document.find("terminal");
            terminal != document.end() && terminal->is_object()) {
            const auto reasonField = terminal->find("reason");
            if (reasonField != terminal->end() && reasonField->is_string()) {
                serverReason = reasonField->get<std::string>();
            }
        }
        return refuse(session_, PlaybackKind::Unavailable,
                      "the server answered outcome \"" + *outcome + "\"" +
                          (serverReason.empty() ? std::string() : ": " + serverReason) +
                          ": there is no original route for this request (§6.3)");
    }

    // The server started a session for this attempt. Every refusal from here
    // terminates it, so a rejected answer leaves nothing running (§7).
    std::string createdSession;
    if (documentIsObject) {
        const auto it = document.find("session_id");
        if (it != document.end() && it->is_string()) {
            createdSession = it->get<std::string>();
        }
    }
    const auto reject = [&](PlaybackKind kind, const std::string& why) {
        OriginalPlayback out = refuse(session_, kind, why);
        if (createdSession.empty()) {
            return out;
        }
        out.sessionId = createdSession;
        out.cleanup = session_.redacted(media::redactText(
            stopSession(transport_, checked.normalizedBaseUrl, request.identity, createdSession,
                        start.attemptId, capabilities)));
        out.reason = session_.redacted(media::redactText(out.reason + "; " + out.cleanup));
        return out;
    };

    const Parsed<PlaybackPlan> parsed = parseOriginalPlaybackPlan(response.body);
    if (!parsed.ok()) {
        // A remux/transcode/non-playable outcome is the server's own refusal of
        // original delivery: keep its reason and offer no alternative (§6.2).
        const PlaybackKind kind = parsed.error == ContractError::NotOriginalQuality
                                      ? PlaybackKind::Unavailable
                                      : PlaybackKind::Malformed;
        return reject(kind, std::string("playback plan refused: ") + contractErrorName(parsed.error) +
                                ": " + parsed.detail);
    }
    const PlaybackPlan& plan = parsed.value;

    // The echoed ids must agree with this request; they still do not prove
    // which release was served (see the quarantine below).
    if (plan.requestedMediaFileId != start.fileId || plan.effectiveMediaFileId != start.fileId) {
        return reject(PlaybackKind::IdentityMismatch,
                      "asked for file \"" + start.fileId + "\" but the plan reports requested \"" +
                          plan.requestedMediaFileId + "\" and effective \"" +
                          plan.effectiveMediaFileId +
                          "\": the server substituted another media file");
    }
    if (plan.sourceMediaFileId != start.fileId) {
        return reject(PlaybackKind::IdentityMismatch,
                      "the plan delivers source file \"" + plan.sourceMediaFileId + "\" but file \"" +
                          start.fileId + "\" was asked for");
    }

    // §6.3: the player starts at the requested position on the source's own
    // timeline. A different start is a different resource, not this request.
    if (std::fabs(plan.timeline.playerStartSeconds - start.startPositionSeconds) > 1e-3) {
        return reject(PlaybackKind::Malformed,
                      "the plan starts the player at " +
                          std::to_string(plan.timeline.playerStartSeconds) + " s but " +
                          std::to_string(start.startPositionSeconds) +
                          " s was requested (§6.3)");
    }

    // §6.3: selected_tracks.audio.id is "file:<file_id>:audio:<index>", so the
    // selection must name this file at the ordinal the plan reports.
    const std::string expectedAudioId =
        "file:" + plan.effectiveMediaFileId + ":audio:" + std::to_string(plan.audioTrackIndex);
    if (plan.audioTrackId != expectedAudioId) {
        return reject(PlaybackKind::Malformed,
                      "the plan selects audio id \"" + plan.audioTrackId +
                          "\" but its own delivery is \"" + expectedAudioId +
                          "\": the selected track is inconsistent (§6.3)");
    }

    // §6.2: the stream URL is the session that owns the bytes this plan
    // describes, so a URL for another session is a different media file.
    const std::string urlSession = streamSession(plan.stream.url);
    const std::string shownUrl = session_.redacted(media::redactUri(plan.stream.url));
    if (urlSession.empty()) {
        return reject(PlaybackKind::Malformed,
                      "the stream URL is not a single /api/v2/stream/{session} path: " + shownUrl);
    }
    if (urlSession != plan.sessionId) {
        return reject(PlaybackKind::IdentityMismatch,
                      "the stream URL belongs to session " + urlSession + " but the plan session is " +
                          plan.sessionId);
    }

    // §6.3: every media request carries X-Silo-Device-Id, and §2 makes it this
    // device's id — otherwise the bytes belong to another device's session.
    const std::string deviceHeader = headerValue(plan.stream.headers, "X-Silo-Device-Id");
    if (deviceHeader.empty()) {
        return reject(PlaybackKind::Malformed, "the plan carries no stream X-Silo-Device-Id header (§6.3)");
    }
    if (deviceHeader != settings.deviceId) {
        return reject(PlaybackKind::IdentityMismatch,
                      "the stream is bound to device \"" + deviceHeader + "\", not this device");
    }

    // Astra 2026-12-13 P0.5: the plan echoes the ids of the request
    // (playback.go:468) and the server may resolve an alternative release
    // (version_handles.go:458-469), so nothing in this answer proves which
    // concrete release the stream carries. A plan is therefore never playable
    // on this evidence: quarantine it, keep the selection for later
    // verification, and never expose an openable stream URI.
    OriginalPlayback out = reject(
        PlaybackKind::Unverified,
        "the plan proves no exact release binding: it only echoes the requested file ids (§6.3) "
        "and the server may resolve another release for the same offer, so which file the stream "
        "carries is unverified. Playback stays blocked until the server supplies an enforceable "
        "exact-release guarantee");
    out.expiresAt = std::nullopt; // §9 states no expiry for the original bytes
    out.plan = plan;
    // The result is diagnostics only: keep the URL with every query value masked.
    out.plan.stream.url = session_.redacted(media::redactUri(plan.stream.url));
    out.uri = session_.redacted(media::redactUri(checked.normalizedBaseUrl + plan.stream.url));
    return out;
}

} // namespace ether
