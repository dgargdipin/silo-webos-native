#include "ether/auth_flow.hpp"

#include <nlohmann/json.hpp>

#include "ether/contract.hpp"

namespace ether {
namespace {

ClientIdentity identityFromSettings(const EtherSettings& s, bool includeToken) {
    ClientIdentity id;
    if (includeToken) id.bearerToken = s.token;
    id.profileId = s.profileId;
    id.client = s.clientName.empty() ? "silo-webos" : s.clientName;
    id.clientVersion = s.clientVersion.empty() ? "0.1" : s.clientVersion;
    id.deviceId = s.deviceId;
    id.deviceName = s.deviceName.empty() ? "LG webOS TV" : s.deviceName;
    id.devicePlatform = s.devicePlatform.empty() ? "webos" : s.devicePlatform;
    id.acceptLanguage = s.language;
    return id;
}

std::string jsonString(const nlohmann::json& obj, const char* key) {
    const auto it = obj.find(key);
    if (it != obj.end() && it->is_string()) return it->get<std::string>();
    return {};
}

int jsonInt(const nlohmann::json& obj, const char* key, int fallback) {
    const auto it = obj.find(key);
    if (it != obj.end() && it->is_number_integer()) return it->get<int>();
    return fallback;
}

AuthTokens parseTokens(const nlohmann::json& obj, const std::string& baseUrl) {
    AuthTokens out;
    out.baseUrl = baseUrl;
    out.accessToken = jsonString(obj, "access_token");
    out.refreshToken = jsonString(obj, "refresh_token");
    if (const auto userIt = obj.find("user"); userIt != obj.end() && userIt->is_object()) {
        out.username = jsonString(*userIt, "username");
        out.profileId = jsonString(*userIt, "id");
    }
    return out;
}

} // namespace

AuthFlowService::AuthFlowService(Transport transport) : transport_(std::move(transport)) {
    thread_ = std::thread([this] { run(); });
}

AuthFlowService::~AuthFlowService() {
    requestStop();
    if (thread_.joinable()) thread_.join();
}

std::uint64_t AuthFlowService::requestDeviceStart(const EtherSettings& settings) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (shuttingDown_) return 0;
    Job job;
    job.id = nextId_++;
    job.kind = JobKind::DeviceStart;
    job.settings = settings;
    const std::uint64_t id = job.id;
    pending_.push_back(std::move(job));
    cv_.notify_one();
    return id;
}

std::uint64_t AuthFlowService::requestDevicePoll(const EtherSettings& settings,
                                                 std::string deviceCode) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (shuttingDown_) return 0;
    Job job;
    job.id = nextId_++;
    job.kind = JobKind::DevicePoll;
    job.settings = settings;
    job.deviceCode = std::move(deviceCode);
    const std::uint64_t id = job.id;
    pending_.push_back(std::move(job));
    cv_.notify_one();
    return id;
}

std::uint64_t AuthFlowService::requestPasswordLogin(const EtherSettings& settings,
                                                    std::string username,
                                                    std::string password) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (shuttingDown_) return 0;
    Job job;
    job.id = nextId_++;
    job.kind = JobKind::PasswordLogin;
    job.settings = settings;
    job.username = std::move(username);
    job.password = std::move(password);
    const std::uint64_t id = job.id;
    pending_.push_back(std::move(job));
    cv_.notify_one();
    return id;
}

std::uint64_t AuthFlowService::requestLogout(const EtherSettings& settings) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (shuttingDown_) return 0;
    Job job;
    job.id = nextId_++;
    job.kind = JobKind::Logout;
    job.settings = settings;
    const std::uint64_t id = job.id;
    pending_.push_back(std::move(job));
    cv_.notify_one();
    return id;
}

std::optional<AuthEvent> AuthFlowService::poll() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (events_.empty()) return std::nullopt;
    AuthEvent ev = std::move(events_.front());
    events_.pop_front();
    return ev;
}

void AuthFlowService::requestStop() {
    stopSource_.request_stop();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        shuttingDown_ = true;
        pending_.clear();
    }
    cv_.notify_all();
}

bool AuthFlowService::joinIfStopped() {
    if (!exited_.load()) return false;
    if (thread_.joinable()) thread_.join();
    return true;
}

void AuthFlowService::run() {
    const std::stop_token cancel = stopSource_.get_token();
    for (;;) {
        Job job;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait(lock, [this] { return shuttingDown_ || !pending_.empty(); });
            if (shuttingDown_ || pending_.empty()) {
                exited_.store(true);
                return;
            }
            job = std::move(pending_.front());
            pending_.pop_front();
        }
        AuthEvent ev = execute(job, cancel);
        std::lock_guard<std::mutex> lock(mutex_);
        if (shuttingDown_) {
            exited_.store(true);
            return;
        }
        events_.push_back(std::move(ev));
        while (events_.size() > 16) events_.pop_front();
    }
}

AuthEvent AuthFlowService::execute(const Job& job, std::stop_token cancel) {
    AuthEvent ev;
    ev.requestId = job.id;

    const SettingsCheck check = checkSettings(job.settings);
    if (!check.ok) {
        ev.kind = job.kind == JobKind::PasswordLogin ? AuthEvent::Kind::PasswordFailed
                                                     : AuthEvent::Kind::DeviceStartFailed;
        ev.error = check.reason;
        return ev;
    }
    if (!transport_) {
        ev.kind = job.kind == JobKind::PasswordLogin ? AuthEvent::Kind::PasswordFailed
                                                     : AuthEvent::Kind::DeviceStartFailed;
        ev.error = "Network transport unavailable";
        return ev;
    }
    const std::string& base = check.normalizedBaseUrl;

    if (job.kind == JobKind::DeviceStart) {
        HttpRequest req;
        req.method = "POST";
        req.url = base + "/api/v2/auth/device/start";
        req.identity = identityFromSettings(job.settings, false);
        req.body = nlohmann::json{
            {"device_name", req.identity.deviceName},
            {"device_platform", req.identity.devicePlatform},
            {"client_purpose", "device_login"},
            {"temporary", false},
        }.dump();
        req.extraHeaders["Content-Type"] = "application/json";
        req.cancel = cancel;
        const HttpResponse resp = transport_(req);
        if (resp.error != HttpError::Ok || (resp.status != 200 && resp.status != 201)) {
            ev.kind = AuthEvent::Kind::DeviceStartFailed;
            if (resp.status == 503) {
                ev.error = "Quick Connect portal is not enabled on this server";
            } else if (resp.status > 0) {
                ev.error = "Server returned HTTP " + std::to_string(resp.status);
            } else {
                ev.error = "Could not reach Ether server";
            }
            return ev;
        }
        const nlohmann::json doc = nlohmann::json::parse(resp.body, nullptr, false);
        if (doc.is_discarded() || !doc.is_object()) {
            ev.kind = AuthEvent::Kind::DeviceStartFailed;
            ev.error = "Unexpected pairing response from server";
            return ev;
        }
        ev.device.baseUrl = base;
        ev.device.deviceCode = jsonString(doc, "device_code");
        ev.device.userCode = jsonString(doc, "user_code");
        ev.device.verificationUri = jsonString(doc, "verification_uri");
        ev.device.verificationUriComplete = jsonString(doc, "verification_uri_complete");
        if (ev.device.verificationUriComplete.empty())
            ev.device.verificationUriComplete = ev.device.verificationUri;
        ev.device.expiresInSeconds = std::max(30, jsonInt(doc, "expires_in", 600));
        ev.device.pollIntervalSeconds = std::max(2, jsonInt(doc, "interval", 5));
        if (ev.device.deviceCode.empty() || ev.device.userCode.empty()) {
            ev.kind = AuthEvent::Kind::DeviceStartFailed;
            ev.error = "Server returned incomplete pairing code";
            return ev;
        }
        ev.kind = AuthEvent::Kind::DeviceStarted;
        return ev;
    }

    if (job.kind == JobKind::DevicePoll) {
        HttpRequest req;
        req.method = "POST";
        req.url = base + "/api/v2/auth/device/poll";
        req.identity = identityFromSettings(job.settings, false);
        req.body = nlohmann::json{{"device_code", job.deviceCode}}.dump();
        req.extraHeaders["Content-Type"] = "application/json";
        req.cancel = cancel;
        const HttpResponse resp = transport_(req);
        if (resp.status == 401 || resp.status == 404 || resp.status == 410) {
            ev.kind = AuthEvent::Kind::DeviceExpired;
            ev.error = "Pairing code expired — generate a new code";
            return ev;
        }
        if (resp.error != HttpError::Ok || resp.status != 200) {
            ev.kind = AuthEvent::Kind::DevicePollError;
            ev.error = "Waiting for server…";
            return ev;
        }
        const nlohmann::json doc = nlohmann::json::parse(resp.body, nullptr, false);
        if (doc.is_discarded() || !doc.is_object()) {
            ev.kind = AuthEvent::Kind::DevicePollError;
            return ev;
        }
        const std::string status = jsonString(doc, "status");
        ev.pollAfterSeconds = std::max(2, jsonInt(doc, "poll_after", 5));
        if (status == "approved") {
            const auto tokIt = doc.find("tokens");
            if (tokIt != doc.end() && tokIt->is_object()) {
                ev.tokens = parseTokens(*tokIt, base);
            } else {
                ev.tokens = parseTokens(doc, base);
            }
            if (!ev.tokens.accessToken.empty()) {
                ev.kind = AuthEvent::Kind::DeviceApproved;
                return ev;
            }
            ev.kind = AuthEvent::Kind::DeviceExpired;
            ev.error = "Approved, but no access token was returned";
            return ev;
        }
        ev.kind = AuthEvent::Kind::DevicePending;
        return ev;
    }

    if (job.kind == JobKind::PasswordLogin) {
        HttpRequest req;
        req.method = "POST";
        req.url = base + "/api/v2/auth/login";
        req.identity = identityFromSettings(job.settings, false);
        req.body = nlohmann::json{
            {"username", job.username},
            {"password", job.password},
            {"provider", "local"},
        }.dump();
        req.extraHeaders["Content-Type"] = "application/json";
        req.cancel = cancel;
        const HttpResponse resp = transport_(req);
        if (resp.status == 401) {
            ev.kind = AuthEvent::Kind::PasswordFailed;
            ev.error = "Incorrect username or password";
            return ev;
        }
        if (resp.status == 429) {
            ev.kind = AuthEvent::Kind::PasswordFailed;
            ev.error = "Too many attempts — wait a moment and try again";
            return ev;
        }
        if (resp.error != HttpError::Ok || resp.status != 200) {
            ev.kind = AuthEvent::Kind::PasswordFailed;
            ev.error = resp.status > 0 ? ("Sign-in failed (HTTP " + std::to_string(resp.status) + ")")
                                       : "Could not reach Ether server";
            return ev;
        }
        const nlohmann::json doc = nlohmann::json::parse(resp.body, nullptr, false);
        if (doc.is_discarded() || !doc.is_object()) {
            ev.kind = AuthEvent::Kind::PasswordFailed;
            ev.error = "Unexpected sign-in response from server";
            return ev;
        }
        ev.tokens = parseTokens(doc, base);
        if (ev.tokens.username.empty()) ev.tokens.username = job.username;
        if (ev.tokens.accessToken.empty()) {
            ev.kind = AuthEvent::Kind::PasswordFailed;
            ev.error = "Server returned no access token";
            return ev;
        }
        ev.kind = AuthEvent::Kind::PasswordSucceeded;
        return ev;
    }

    // Best-effort logout
    if (!job.settings.token.empty()) {
        HttpRequest req;
        req.method = "POST";
        req.url = base + "/api/v2/auth/logout";
        req.identity = identityFromSettings(job.settings, true);
        req.cancel = cancel;
        (void)transport_(req);
    }
    ev.kind = AuthEvent::Kind::LogoutCompleted;
    return ev;
}

} // namespace ether
