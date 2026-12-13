#pragma once

#include <functional>
#include <map>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

#include "ether/contract.hpp"

// The Ether connection the owner enters on the TV: a base URL (docs/ether/api.md
// §1), a bearer token, an optional profile id and the device headers of §2.
// This class owns no sockets and writes nothing: the caller injects a
// Transport, and settingsToJson()/settingsFromJson() are all the state worker
// needs to persist.
namespace ether {

struct EtherSettings {
    // Origin plus the deployment's optional path prefix, e.g.
    // "https://nas:8090/silo". Never a compiled-in host (§1).
    std::string baseUrl;
    std::string token;     // bearer credential; "Bearer <token>" on the wire
    std::string profileId; // X-Profile-Id, optional
    std::string clientName;     // X-Silo-Client
    std::string clientVersion;  // X-Silo-Client-Version
    std::string deviceId;       // X-Silo-Device-Id
    std::string deviceName;     // X-Silo-Device-Name
    std::string devicePlatform; // X-Silo-Device-Platform
    std::string language;       // Accept-Language
};

struct SettingsCheck {
    bool ok = false;
    std::string reason;            // why the settings were refused; empty when ok
    std::string normalizedBaseUrl; // origin + prefix, no trailing slash
};

// http/https only, a non-empty host, no userinfo, no query or fragment, and no
// trailing slash. The deployment's prefix is kept verbatim.
SettingsCheck checkSettings(const EtherSettings& settings);

struct HttpRequest {
    std::string method;
    std::string url; // absolute: normalized base URL + server-relative path
    std::map<std::string, std::string> headers;
};

// status 0 means the request never reached the server; `error` then says why.
struct HttpResponse {
    int status = 0;
    std::string body;
    std::string error;
};

// Injected by the caller: no network code lives in this class, so tests pass a
// fake and the state worker passes the real client.
using Transport = std::function<HttpResponse(const HttpRequest&)>;

enum class SessionState {
    Unconfigured,  // settings refused (reason says why); nothing can be sent
    Configured,    // settings valid, capabilities handshake not done yet
    Authenticated, // handshake parsed, allowed and original_http offered
    Expired,       // server refused the credential (401): sign in again
    Failed,        // transport, HTTP or contract failure; reason says which
};

const char* sessionStateName(SessionState state);

struct SessionStatus {
    SessionState state = SessionState::Unconfigured;
    std::string reason; // redacted; empty only for Configured and Authenticated
};

nlohmann::json settingsToJson(const EtherSettings& settings);

struct SettingsLoad {
    bool ok = false;
    std::string reason; // why the document was refused; empty when ok
    EtherSettings settings;
};

// Absent members read as empty; a member of the wrong type refuses the whole
// document instead of silently dropping the value.
SettingsLoad settingsFromJson(const nlohmann::json& document);

class EtherSession {
public:
    EtherSession(Transport transport, EtherSettings settings = {});

    // Re-validates and drops the capabilities of the previous settings.
    void applySettings(const EtherSettings& settings);
    const EtherSettings& settings() const { return settings_; }

    const SessionStatus& status() const { return status_; }

    // GET <base>/api/v2/playback/capabilities (§4), the documented handshake.
    // Authenticated only when the document parses, is allowed and offers
    // original_http; 401 is Expired and is never retried with an empty token.
    bool refreshCapabilities();
    const PlaybackCapabilities& capabilities() const { return capabilities_; }

    // One documented GET through the injected transport. The path must be
    // server-relative so the base URL cannot be bypassed. A 401 answer turns
    // the credential state Expired; it is never retried.
    HttpResponse getJson(const std::string& path,
                         const std::map<std::string, std::string>& headers = {});

    // Every string that reaches a log or the UI passes through here: the bearer
    // token and any ?token= value become "***".
    std::string redacted(std::string_view text) const;

    // "Ether <base URL> state=<state>" — safe to display.
    std::string description() const;

private:
    void setStatus(SessionState state, std::string reason = {});
    std::map<std::string, std::string> documentedHeaders() const;

    Transport transport_;
    EtherSettings settings_;
    std::string base_; // normalized base URL; empty when unconfigured
    SessionStatus status_;
    PlaybackCapabilities capabilities_;
};

} // namespace ether
