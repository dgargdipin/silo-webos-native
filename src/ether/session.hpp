#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>

#include <nlohmann/json.hpp>

#include "ether/contract.hpp"
#include "ether/http_client.hpp"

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
    std::string token;        // bearer credential; "Bearer <token>" on the wire
    std::string refreshToken; // refresh token for silent renewal on 401 (never logged)
    std::string username;     // display name of signed-in Ether user (optional)
    std::string profileId;    // X-Profile-Id, optional
    // Stable scope ids, persisted when known. The catalogue cache is keyed by
    // {serverId, accountId, profileId}; local-only sources have their own scope.
    std::string serverId;
    std::string accountId;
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

// The transport contract is owned by ether/http_client.hpp (one definition in
// the tree). This class only injects it so tests use a fake and the state
// worker passes the real client.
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
    bool present = false; // false when the file was absent and defaults were returned
    std::string reason;   // why the document was refused; empty when ok
    EtherSettings settings;
};

// Absent members read as empty; a member of the wrong type refuses the whole
// document instead of silently dropping the value.
SettingsLoad settingsFromJson(const nlohmann::json& document);

// Durable settings file under the verified state directory. The document is the
// one written by settingsToJson(); a missing file returns `defaults` with
// ok=true and present=false. The token is written 0600 by the atomic store.
SettingsLoad loadSettingsFile(const std::string& path, const EtherSettings& defaults);
bool saveSettingsFile(const std::string& path, const EtherSettings& settings,
                      std::string& error);

// What one asynchronous settings save did. SessionOnly means the settings are
// accepted for this running session only; DurabilityUncertain means the file
// may already hold the document but its directory barrier failed.
enum class SettingsWriteOutcome { Applied, SessionOnly, DurabilityUncertain, Failed };
const char* settingsWriteOutcomeName(SettingsWriteOutcome outcome);

struct SettingsWriteResult {
    std::uint64_t id = 0;
    SettingsWriteOutcome outcome = SettingsWriteOutcome::Failed;
    std::string error;
};

// Bounded off-frame settings writer. `save()` enqueues one write and never
// touches the disk from the calling thread; the worker refuses to overwrite an
// existing corrupt/unreadable settings document (the load failure stays
// visible instead of being silently replaced), writes through the same atomic
// 0600 JSON store and publishes one immutable result per request.
class SettingsWriter {
public:
    static constexpr std::size_t kMaxPending = 16;
    static constexpr std::size_t kMaxRetainedResults = 32;

    explicit SettingsWriter(std::string path);
    ~SettingsWriter();
    SettingsWriter(const SettingsWriter&) = delete;
    SettingsWriter& operator=(const SettingsWriter&) = delete;

    // Returns 0 when the bounded queue is full or the writer is stopping.
    std::uint64_t save(const EtherSettings& settings);
    std::optional<SettingsWriteResult> poll();
    void requestStop();
    bool stopped() const { return exited_.load(); }
    bool joinIfStopped();

private:
    struct Request {
        std::uint64_t id = 0;
        EtherSettings settings;
    };
    void run();

    const std::string path_;
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<Request> pending_;
    std::deque<SettingsWriteResult> results_;
    std::uint64_t nextId_ = 1;
    bool shuttingDown_ = false;
    std::atomic<bool> exited_{false};
    std::thread thread_;
};

class EtherSession {
public:
    EtherSession() = default;
    EtherSession(Transport transport, EtherSettings settings = {});

    // Re-validates and drops the capabilities of the previous settings.
    void applySettings(const EtherSettings& settings);
    const EtherSettings& settings() const { return settings_; }
    void setTokenRefreshHandler(std::function<void(const EtherSettings&)> handler) {
        onTokensRefreshed_ = std::move(handler);
    }

    const SessionStatus& status() const { return status_; }
    void expire() { setStatus(SessionState::Expired, "Credential rejected"); }

    // GET <base>/api/v2/playback/capabilities (§4), the documented handshake.
    // Authenticated only when the document parses, is allowed and offers
    // original_http; 401 is Expired and is never retried with an empty token.
    // `cancel` aborts the in-flight transfer when the owning worker stops.
    bool refreshCapabilities(std::stop_token cancel = {});
    const PlaybackCapabilities& capabilities() const { return capabilities_; }
    bool capabilitiesTransientFailure() const { return capabilitiesTransientFailure_; }
    int lastCapabilitiesHttpStatus() const { return lastCapabilitiesHttpStatus_; }

    // One documented GET through the injected transport. The path must be
    // server-relative so the base URL cannot be bypassed. A 401 answer turns
    // the credential state Expired; it is never retried.
    HttpResponse getJson(const std::string& path,
                         const std::map<std::string, std::string>& headers = {},
                         std::stop_token cancel = {});

    // One documented bodyless mutation (POST/PUT/DELETE) through the injected
    // transport with the same base-URL, header, and 401 rules as getJson.
    HttpResponse sendAction(const std::string& method, const std::string& path,
                            std::stop_token cancel = {});

    // One documented JSON mutation (POST/PUT/DELETE) with Content-Type: application/json.
    HttpResponse sendJson(const std::string& method, const std::string& path,
                          const std::string& jsonBody, std::stop_token cancel = {});

    // The injected transport, for a service that owns its own worker session.
    const Transport& transport() const { return transport_; }

    // Every string that reaches a log or the UI passes through here: the bearer
    // token and any ?token= value become "***".
    std::string redacted(std::string_view text) const;

    // "Ether <base URL> state=<state>" — safe to display.
    std::string description() const;

private:
    bool tryRefreshToken(std::stop_token cancel);
    void setStatus(SessionState state, std::string reason = {});
    std::map<std::string, std::string> documentedHeaders() const;
    ClientIdentity identity() const;

    Transport transport_;
    EtherSettings settings_;
    std::function<void(const EtherSettings&)> onTokensRefreshed_;
    std::string base_; // normalized base URL; empty when unconfigured
    SessionStatus status_;
    PlaybackCapabilities capabilities_;
    bool capabilitiesTransientFailure_ = false;
    int lastCapabilitiesHttpStatus_ = 0;
};

} // namespace ether
