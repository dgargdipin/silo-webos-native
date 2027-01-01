#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>

#include "ether/session.hpp"

namespace ether {

struct DeviceAuthSession {
    std::string baseUrl;
    std::string deviceCode;
    std::string userCode;
    std::string verificationUri;
    std::string verificationUriComplete;
    int expiresInSeconds = 600;
    int pollIntervalSeconds = 5;
};

struct AuthTokens {
    std::string baseUrl;
    std::string accessToken;
    std::string refreshToken;
    std::string username;
    std::string profileId;
};

struct AuthEvent {
    enum class Kind {
        DeviceStarted,
        DeviceStartFailed,
        DevicePending,
        DeviceApproved,
        DeviceExpired,
        DevicePollError,
        PasswordSucceeded,
        PasswordFailed,
        LogoutCompleted,
    };

    std::uint64_t requestId = 0;
    Kind kind = Kind::DeviceStartFailed;
    DeviceAuthSession device;
    AuthTokens tokens;
    int pollAfterSeconds = 5;
    std::string error;
};

// Off-frame asynchronous authentication service for Ether's v2 device-code
// pairing (QR / Quick Connect), username+password login, and logout.
class AuthFlowService {
public:
    explicit AuthFlowService(Transport transport);
    ~AuthFlowService();
    AuthFlowService(const AuthFlowService&) = delete;
    AuthFlowService& operator=(const AuthFlowService&) = delete;

    std::uint64_t requestDeviceStart(const EtherSettings& settings);
    std::uint64_t requestDevicePoll(const EtherSettings& settings, std::string deviceCode);
    std::uint64_t requestPasswordLogin(const EtherSettings& settings, std::string username,
                                       std::string password);
    std::uint64_t requestLogout(const EtherSettings& settings);

    std::optional<AuthEvent> poll();
    void requestStop();
    bool stopped() const { return exited_.load(); }
    bool joinIfStopped();

private:
    enum class JobKind { DeviceStart, DevicePoll, PasswordLogin, Logout };
    struct Job {
        std::uint64_t id = 0;
        JobKind kind = JobKind::DeviceStart;
        EtherSettings settings;
        std::string deviceCode;
        std::string username;
        std::string password;
    };

    void run();
    AuthEvent execute(const Job& job, std::stop_token cancel);

    Transport transport_;
    std::stop_source stopSource_;
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<Job> pending_;
    std::deque<AuthEvent> events_;
    std::uint64_t nextId_ = 1;
    bool shuttingDown_ = false;
    std::atomic<bool> exited_{false};
    std::thread thread_;
};

} // namespace ether
