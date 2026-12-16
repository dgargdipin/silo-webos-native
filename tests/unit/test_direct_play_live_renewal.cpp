// Live Ether direct-play renewal wired through RangeAvio's owning prefetch
// thread: conservative pre-expiry deadline, 403 expiry signal vs generic 403,
// single-flight candidate probe at the current first missing byte, seek during
// renewal, validator/412/length/encoding failures, no stale uncommitted bytes,
// and the one monotonic 20-second refill deadline (renewal never extends it).
#include <doctest.h>
#if defined(SILO_HAVE_FFMPEG) && defined(SILO_HAVE_LIBCURL)
#define __STDC_CONSTANT_MACROS
extern "C" {
#include <libavformat/avformat.h>
#include <libavutil/error.h>
}
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "player/range_avio.hpp"

namespace {

using namespace std::chrono_literals;
constexpr int64_t kWin = 2 * 1024 * 1024;
constexpr int64_t kSecNs = 1000LL * 1000 * 1000;
const char* kOldSecret = "rh_OLD_123456secret";
const char* kNewSecret = "rh_NEW_654321secret";
const char* kMediaSecret = "SIG-SECRET-LIVE";

bool sendAll(int fd, const std::string& s) {
    size_t off = 0;
    while (off < s.size()) {
        const ssize_t n = ::send(fd, s.data() + off, s.size() - off, MSG_NOSIGNAL);
        if (n <= 0) return false;
        off += (size_t)n;
    }
    return true;
}

struct FakeClock {
    std::atomic<int64_t> ns{1000LL * kSecNs};
    int64_t now() const { return ns.load(); }
    void set(int64_t value) { ns.store(value); }
    void advance(int64_t delta) { ns.fetch_add(delta); }
};

// Scripted loopback origin serving /old and /new with the same immutable
// representation shape (same length and strong ETag) but distinguishable
// uncommitted bytes (0xAA old vs 0x55 new) so a stale splice is visible.
struct LiveServer {
    struct Request {
        std::string path;
        int64_t start = 0;
        int64_t end = 0;
        std::string ifMatch;
    };
    struct Behavior {
        std::string newEtag = "\"etag-1\"";
        int64_t newTotalDelta = 0;
        bool newGzip = false;
        bool new412 = false;
        bool old403AfterFirst = false;
        bool holdOldAfterFirst = false;
        int newDelayMs = 0;
    };

    LiveServer() : payload(kPayloadBytes) {
        for (int64_t i = 0; i < kPayloadBytes; ++i)
            payload[(size_t)i] = i < kWin ? uint8_t(0x11) : uint8_t(0x55);
    }
    ~LiveServer() {
        {
            std::lock_guard<std::mutex> lock(m);
            stop = true;
            releaseOld = true;
        }
        cv.notify_all();
        if (th.joinable()) th.join();
        if (listenFd >= 0) ::close(listenFd);
    }
    bool start() {
        listenFd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (listenFd < 0) return false;
        int one = 1;
        ::setsockopt(listenFd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        a.sin_port = 0;
        if (::bind(listenFd, (sockaddr*)&a, sizeof(a)) < 0 || ::listen(listenFd, 16) < 0)
            return false;
        socklen_t len = sizeof(a);
        ::getsockname(listenFd, (sockaddr*)&a, &len);
        port = ntohs(a.sin_port);
        th = std::thread([this] { loop(); });
        return true;
    }
    std::string base() const { return "http://127.0.0.1:" + std::to_string(port); }
    std::string oldUrl() const { return base() + "/old?token=OLD-" + kMediaSecret; }
    std::string newUrl() const { return base() + "/new?token=NEW-" + kMediaSecret; }

    void setBehavior(const Behavior& b) {
        std::lock_guard<std::mutex> lock(m);
        behavior = b;
    }
    void releaseHeldOld() {
        {
            std::lock_guard<std::mutex> lock(m);
            releaseOld = true;
        }
        cv.notify_all();
    }
    std::vector<Request> requests() const {
        std::lock_guard<std::mutex> lock(m);
        return recorded;
    }
    bool waitFor(const std::function<bool(const std::vector<Request>&)>& predicate,
                 int timeoutMs = 4000) {
        std::unique_lock<std::mutex> lock(m);
        return cv.wait_for(lock, std::chrono::milliseconds(timeoutMs),
                           [&] { return stop || predicate(recorded); });
    }

    int listenFd = -1;
    uint16_t port = 0;
    std::thread th;
    std::atomic<bool> stop{false};
    std::vector<uint8_t> payload;
    mutable std::mutex m;
    std::condition_variable cv;
    Behavior behavior;
    bool releaseOld = false;
    int oldRequests = 0;
    std::vector<Request> recorded;
    static constexpr int64_t kPayloadBytes = 6 * 1024 * 1024;

private:
    uint8_t byteAt(const std::string& path, int64_t offset) const {
        if (offset < kWin) return 0x11;
        return path == "/old" ? uint8_t(0xAA) : uint8_t(0x55);
    }
    void loop() {
        while (!stop.load()) {
            fd_set rf;
            FD_ZERO(&rf);
            FD_SET(listenFd, &rf);
            timeval tv{0, 100000};
            if (::select(listenFd + 1, &rf, nullptr, nullptr, &tv) <= 0) continue;
            const int fd = ::accept(listenFd, nullptr, nullptr);
            if (fd < 0) continue;
            handle(fd);
            ::close(fd);
        }
    }
    void handle(int fd) {
        std::string req;
        char buf[4096];
        while (req.find("\r\n\r\n") == std::string::npos && req.size() < 65536) {
            const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
            if (n <= 0) return;
            req.append(buf, (size_t)n);
        }
        std::string path, range, ifMatch;
        {
            const auto sp1 = req.find(' ');
            const auto sp2 = req.find(' ', sp1 + 1);
            if (sp1 != std::string::npos) path = req.substr(sp1 + 1, sp2 - sp1 - 1);
            if (const auto q = path.find('?'); q != std::string::npos) path = path.substr(0, q);
            std::string low = req;
            for (char& c : low) c = (char)std::tolower((unsigned char)c);
            if (const auto rp = low.find("\nrange:"); rp != std::string::npos) {
                const auto e = req.find("\r", rp);
                range = req.substr(rp + 7, e - (rp + 7));
                while (!range.empty() && range.front() == ' ') range.erase(range.begin());
            }
            if (const auto ip = low.find("\nif-match:"); ip != std::string::npos) {
                const auto e = req.find_first_of("\r\n", ip + 10);
                ifMatch = req.substr(ip + 10, e - (ip + 10));
                while (!ifMatch.empty() && ifMatch.front() == ' ') ifMatch.erase(ifMatch.begin());
                while (!ifMatch.empty() && ifMatch.back() == ' ') ifMatch.pop_back();
            }
        }
        int64_t s = 0, e = LiveServer::kPayloadBytes - 1;
        if (!range.empty()) std::sscanf(range.c_str(), "bytes=%lld-%lld", (long long*)&s, (long long*)&e);
        Request record{path, s, e, ifMatch};
        Behavior b;
        {
            std::unique_lock<std::mutex> lock(m);
            recorded.push_back(record);
            ++oldRequests;
            b = behavior;
            cv.notify_all();
            if (path == "/old" && s >= kWin && b.holdOldAfterFirst) {
                cv.wait_for(lock, std::chrono::seconds(5), [&] { return releaseOld || stop.load(); });
            }
        }
        if (path == "/old" && s >= kWin && b.old403AfterFirst) {
            sendAll(fd, "HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
            return;
        }
        if (path == "/new" && b.newDelayMs > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(b.newDelayMs));
        }
        if (path == "/new" && b.new412) {
            sendAll(fd, "HTTP/1.1 412 Precondition Failed\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
            return;
        }
        if (path != "/old" && path != "/new") {
            sendAll(fd, "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
            return;
        }
        const int64_t total = LiveServer::kPayloadBytes + (path == "/new" ? b.newTotalDelta : 0);
        if (e >= total) e = total - 1;
        if (s < 0 || s >= LiveServer::kPayloadBytes || e < s) {
            sendAll(fd, "HTTP/1.1 416 Range Not Satisfiable\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
            return;
        }
        const int64_t bodyEnd = std::min<int64_t>(e, LiveServer::kPayloadBytes - 1);
        const std::string etag = path == "/new" ? b.newEtag : std::string("\"etag-1\"");
        std::string h = "HTTP/1.1 206 Partial Content\r\nContent-Type: application/octet-stream\r\n"
                        "Content-Length: " + std::to_string(bodyEnd - s + 1) +
                        "\r\nContent-Range: bytes " + std::to_string(s) + "-" +
                        std::to_string(bodyEnd) + "/" + std::to_string(total) +
                        "\r\nETag: " + etag + "\r\n";
        h += path == "/new" && b.newGzip ? "Content-Encoding: gzip\r\n"
                                         : "Content-Encoding: identity\r\n";
        h += "Connection: close\r\n\r\n";
        if (!sendAll(fd, h)) return;
        std::string body;
        body.resize((size_t)(bodyEnd - s + 1));
        for (int64_t i = s; i <= bodyEnd; ++i)
            body[(size_t)(i - s)] = (char)byteAt(path, i);
        sendAll(fd, body);
    }
};

struct RenewalRecorder {
    std::mutex m;
    std::condition_variable cv;
    std::vector<std::pair<uint64_t, uint64_t>> requests;
    void record(uint64_t attempt, uint64_t oldGen) {
        {
            std::lock_guard<std::mutex> lock(m);
            requests.push_back({attempt, oldGen});
        }
        cv.notify_all();
    }
    bool waitFor(int timeoutMs = 4000) {
        std::unique_lock<std::mutex> lock(m);
        return cv.wait_for(lock, std::chrono::milliseconds(timeoutMs),
                           [&] { return !requests.empty(); });
    }
    size_t count() {
        std::lock_guard<std::mutex> lock(m);
        return requests.size();
    }
};

player::RangeAvio::GrantExpectations baseExpectations(
    const LiveServer& server, std::shared_ptr<player::RangeAvio::DirectPlayTransportControl> control,
    int64_t ttlNs = 100 * kSecNs) {
    player::RangeAvio::GrantExpectations exp;
    exp.mediaUrl = server.oldUrl();
    exp.strongEtag = "\"etag-1\"";
    exp.byteLength = LiveServer::kPayloadBytes;
    exp.contentEncoding = "identity";
    exp.editionId = "ed_1";
    exp.representationId = "rep_1";
    exp.attempt = 7;
    exp.grantGeneration = 1;
    exp.grantId = "g_1";
    exp.renewalHandle = kOldSecret;
    exp.selection = "explicit";
    exp.itemId = "item-1";
    exp.expiresAt = "2026-12-15T20:00:00Z";
    exp.serverTime = "2026-12-15T20:00:00Z";
    exp.remainingTtlNs = ttlNs;
    exp.renewalLeadNs = 5 * kSecNs;
    exp.control = std::move(control);
    return exp;
}

player::RangeAvio::GrantExpectations rotatedExpectations(
    const LiveServer& server, const player::RangeAvio::GrantExpectations& old,
    int64_t ttlNs = 100 * kSecNs) {
    player::RangeAvio::GrantExpectations next = old;
    next.mediaUrl = server.newUrl();
    next.grantId = "g_2";
    next.renewalHandle = kNewSecret;
    next.grantGeneration = 2;
    next.remainingTtlNs = ttlNs;
    return next;
}

std::vector<uint8_t> readBytes(player::RangeAvio& avio, int count) {
    std::vector<uint8_t> out((size_t)count, 0);
    int off = 0;
    while (off < count) {
        const int n = avio_read(avio.context(), out.data() + off, count - off);
        if (n <= 0) break;
        off += n;
    }
    out.resize((size_t)off);
    return out;
}

} // namespace

TEST_CASE("live renewal: pre-expiry rotation re-probes new URL, discards old prefetched bytes and keeps If-Match") {
    LiveServer server;
    REQUIRE(server.start());
    FakeClock clock;
    RenewalRecorder renewal;
    auto control = std::make_shared<player::RangeAvio::DirectPlayTransportControl>();
    control->setClock([&] { return clock.now(); });
    control->setRenewalRequest([&](uint64_t a, uint64_t old) { renewal.record(a, old); });
    auto exp = baseExpectations(server, control, 100 * kSecNs);
    player::RangeAvio avio;
    std::string err;
    REQUIRE(avio.open(exp.mediaUrl, err, player::RangeAvio::RangePolicy::Strict, &exp));
    // Prefetch the old-generation second window (0xAA) before renewal.
    REQUIRE(server.waitFor([&](const auto& reqs) {
        int n = 0;
        for (const auto& r : reqs) if (r.path == "/old") ++n;
        return n >= 2;
    }));
    // Advance to just before expiry; the conservative deadline triggers one renewal.
    clock.advance(96 * kSecNs);
    REQUIRE(renewal.waitFor());
    REQUIRE(renewal.count() == 1);
    CHECK(renewal.requests[0].first == 7);
    CHECK(renewal.requests[0].second == 1);
    CHECK(avio.grantGeneration() == 1); // not rotated until the real probe validates

    auto next = rotatedExpectations(server, exp, 100 * kSecNs);
    REQUIRE(control->submitGrantRotation(7, 1, next));
    const auto waitDeadline = std::chrono::steady_clock::now() + 4s;
    while (avio.grantRenewals() == 0 && std::chrono::steady_clock::now() < waitDeadline)
        std::this_thread::sleep_for(5ms);
    REQUIRE(avio.grantRenewals() == 1);
    CHECK(avio.grantGeneration() == 2);
    // New URL was probed at the current first missing byte with If-Match.
    bool sawNewProbe = false;
    for (const auto& r : server.requests()) {
        if (r.path == "/new" && r.start == kWin) {
            sawNewProbe = true;
            CHECK(r.ifMatch == "\"etag-1\"");
        }
    }
    CHECK(sawNewProbe);

    // Read first validated window then the second: old uncommitted 0xAA bytes
    // must not be published; the new generation's 0x55 bytes are served.
    const auto first = readBytes(avio, (int)kWin);
    REQUIRE((int64_t)first.size() == kWin);
    for (uint8_t b : first) CHECK(b == 0x11);
    const auto second = readBytes(avio, (int)kWin);
    REQUIRE((int64_t)second.size() == kWin);
    for (uint8_t b : second) CHECK(b == 0x55);
    CHECK(avio.grantFailureReason().empty());
    const auto status = control->status();
    CHECK(status.valid);
    CHECK(status.renewals == 1);
    CHECK(status.grantGeneration == 2);
    CHECK(status.reasonCode.empty());
    // Successful renewal while healthy does not invent a refill timeout.
    CHECK_FALSE(avio.grantTerminalFailure());
}

TEST_CASE("live renewal: generic 403 before expiry is terminal and never triggers renewal") {
    LiveServer server;
    LiveServer::Behavior b;
    b.old403AfterFirst = true;
    server.setBehavior(b);
    REQUIRE(server.start());
    FakeClock clock;
    RenewalRecorder renewal;
    auto control = std::make_shared<player::RangeAvio::DirectPlayTransportControl>();
    control->setClock([&] { return clock.now(); });
    control->setRenewalRequest([&](uint64_t a, uint64_t old) { renewal.record(a, old); });
    auto exp = baseExpectations(server, control, 100 * kSecNs);
    player::RangeAvio avio;
    std::string err;
    REQUIRE(avio.open(exp.mediaUrl, err, player::RangeAvio::RangePolicy::Strict, &exp));
    // Read past the first window: old origin answers 403 far before expiry.
    const auto first = readBytes(avio, (int)kWin);
    REQUIRE((int64_t)first.size() == kWin);
    std::vector<uint8_t> buf(4096);
    int rc = 0;
    for (int i = 0; i < 200; ++i) {
        rc = avio_read(avio.context(), buf.data(), (int)buf.size());
        if (rc < 0) break;
        std::this_thread::sleep_for(5ms);
    }
    CHECK(rc < 0);
    CHECK(renewal.count() == 0);
    CHECK(avio.grantFailureReason().find("STRICT_GRANT_MEDIA_AUTH_REFUSED") != std::string::npos);
    CHECK(avio.lastError().find(kMediaSecret) == std::string::npos);
}

TEST_CASE("live renewal: a 403 recognised as expiry signal on a held transfer renews exactly once") {
    LiveServer server;
    LiveServer::Behavior b;
    b.old403AfterFirst = true;
    b.holdOldAfterFirst = true;
    server.setBehavior(b);
    REQUIRE(server.start());
    FakeClock clock;
    RenewalRecorder renewal;
    auto control = std::make_shared<player::RangeAvio::DirectPlayTransportControl>();
    control->setClock([&] { return clock.now(); });
    control->setRenewalRequest([&](uint64_t a, uint64_t old) { renewal.record(a, old); });
    auto exp = baseExpectations(server, control, 100 * kSecNs);
    player::RangeAvio avio;
    std::string err;
    REQUIRE(avio.open(exp.mediaUrl, err, player::RangeAvio::RangePolicy::Strict, &exp));
    // Second old request is held; advance to expiry due and only then release it
    // with 403 so the reader recognises a provider expiry signal.
    REQUIRE(server.waitFor([&](const auto& reqs) {
        int n = 0;
        for (const auto& r : reqs) if (r.path == "/old") ++n;
        return n >= 2;
    }));
    clock.advance(96 * kSecNs);
    server.releaseHeldOld();
    REQUIRE(renewal.waitFor());
    CHECK(renewal.count() == 1);
    auto next = rotatedExpectations(server, exp, 100 * kSecNs);
    REQUIRE(control->submitGrantRotation(7, 1, next));
    const auto waitDeadline = std::chrono::steady_clock::now() + 4s;
    while (avio.grantRenewals() == 0 && std::chrono::steady_clock::now() < waitDeadline)
        std::this_thread::sleep_for(5ms);
    REQUIRE(avio.grantRenewals() == 1);
    CHECK(avio.grantGeneration() == 2);
    CHECK(renewal.count() == 1); // single-flight: no second renewal
    const auto first = readBytes(avio, (int)kWin);
    REQUIRE((int64_t)first.size() == kWin);
    const auto second = readBytes(avio, (int)kWin);
    REQUIRE((int64_t)second.size() == kWin);
    for (uint8_t byte : second) CHECK(byte == 0x55);
}

TEST_CASE("live renewal: failed renewal stops with a named reason and never falls back") {
    LiveServer server;
    REQUIRE(server.start());
    FakeClock clock;
    RenewalRecorder renewal;
    auto control = std::make_shared<player::RangeAvio::DirectPlayTransportControl>();
    control->setClock([&] { return clock.now(); });
    control->setRenewalRequest([&](uint64_t a, uint64_t old) { renewal.record(a, old); });
    auto exp = baseExpectations(server, control, 100 * kSecNs);
    player::RangeAvio avio;
    std::string err;
    REQUIRE(avio.open(exp.mediaUrl, err, player::RangeAvio::RangePolicy::Strict, &exp));
    clock.advance(96 * kSecNs);
    REQUIRE(renewal.waitFor());
    REQUIRE(control->submitRenewalFailure(
        7, 1, "AUTH_REVOKED",
        "upstream https://provider.example/x?sig=LEAK-SECRET token=TOKEN-SECRET"));
    const auto deadline = std::chrono::steady_clock::now() + 4s;
    while (!avio.grantTerminalFailure() && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(5ms);
    REQUIRE(avio.grantTerminalFailure());
    CHECK(avio.grantFailureReason() == "AUTH_REVOKED");
    CHECK(avio.grantGeneration() == 1);
    CHECK(avio.grantRenewals() == 0);
    std::vector<uint8_t> buf(1024);
    CHECK(avio_read(avio.context(), buf.data(), (int)buf.size()) == AVERROR(EIO));
    const std::string text = avio.lastError() + control->status().detail +
                             control->status().reasonCode;
    CHECK(text.find("LEAK-SECRET") == std::string::npos);
    CHECK(text.find("TOKEN-SECRET") == std::string::npos);
    CHECK(text.find("provider.example") == std::string::npos);
    CHECK(control->status().reasonCode == "AUTH_REVOKED");
    CHECK(renewal.count() == 1);
}

TEST_CASE("live renewal: probe identity, validator, length, encoding and 412 failures never rotate") {
    struct Case {
        const char* name;
        std::function<void(LiveServer::Behavior&)> configure;
        const char* expected;
    };
    const std::vector<Case> cases = {
        {"etag", [](LiveServer::Behavior& b) { b.newEtag = "\"etag-2\""; }, "VALIDATOR_CHANGED"},
        {"412", [](LiveServer::Behavior& b) { b.new412 = true; }, "VALIDATOR_CHANGED"},
        {"length", [](LiveServer::Behavior& b) { b.newTotalDelta = 1; }, "LENGTH_CHANGED"},
        {"gzip", [](LiveServer::Behavior& b) { b.newGzip = true; }, "IDENTITY_ENCODING_REQUIRED"},
    };
    for (const Case& c : cases) {
        CAPTURE(c.name);
        LiveServer server;
        LiveServer::Behavior b;
        c.configure(b);
        server.setBehavior(b);
        REQUIRE(server.start());
        FakeClock clock;
        RenewalRecorder renewal;
        auto control = std::make_shared<player::RangeAvio::DirectPlayTransportControl>();
        control->setClock([&] { return clock.now(); });
        control->setRenewalRequest([&](uint64_t a, uint64_t old) { renewal.record(a, old); });
        auto exp = baseExpectations(server, control, 100 * kSecNs);
        player::RangeAvio avio;
        std::string err;
        REQUIRE(avio.open(exp.mediaUrl, err, player::RangeAvio::RangePolicy::Strict, &exp));
        clock.advance(96 * kSecNs);
        REQUIRE(renewal.waitFor());
        auto next = rotatedExpectations(server, exp, 100 * kSecNs);
        REQUIRE(control->submitGrantRotation(7, 1, next));
        const auto deadline = std::chrono::steady_clock::now() + 4s;
        while (!avio.grantTerminalFailure() && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(5ms);
        REQUIRE(avio.grantTerminalFailure());
        CHECK(avio.grantFailureReason() == c.expected);
        CHECK(avio.grantGeneration() == 1);
        CHECK(avio.grantRenewals() == 0);
        CHECK(avio.lastError().find(kMediaSecret) == std::string::npos);
        CHECK(avio.lastError().find(kNewSecret) == std::string::npos);
        CHECK(avio.lastError().find("etag-2") == std::string::npos);
        std::vector<uint8_t> buf(1024);
        CHECK(avio_read(avio.context(), buf.data(), (int)buf.size()) == AVERROR(EIO));
    }
}

TEST_CASE("live renewal: seek during renewal keeps the operation and re-probes the new first missing byte") {
    LiveServer server;
    LiveServer::Behavior b;
    b.newDelayMs = 60;
    server.setBehavior(b);
    REQUIRE(server.start());
    FakeClock clock;
    RenewalRecorder renewal;
    auto control = std::make_shared<player::RangeAvio::DirectPlayTransportControl>();
    control->setClock([&] { return clock.now(); });
    control->setRenewalRequest([&](uint64_t a, uint64_t old) { renewal.record(a, old); });
    auto exp = baseExpectations(server, control, 100 * kSecNs);
    player::RangeAvio avio;
    std::string err;
    REQUIRE(avio.open(exp.mediaUrl, err, player::RangeAvio::RangePolicy::Strict, &exp));
    clock.advance(96 * kSecNs);
    REQUIRE(renewal.waitFor());
    auto next = rotatedExpectations(server, exp, 100 * kSecNs);
    REQUIRE(control->submitGrantRotation(7, 1, next));
    // Wait for the first probe at the pre-seek first missing byte (2 MiB).
    REQUIRE(server.waitFor([&](const auto& reqs) {
        for (const auto& r : reqs)
            if (r.path == "/new" && r.start == kWin) return true;
        return false;
    }));
    // Seek outside the validated window while the probe/renewal is in flight.
    const int64_t seekTarget = 3 * 1024 * 1024 + 123;
    REQUIRE(avio_seek(avio.context(), seekTarget, SEEK_SET) == seekTarget);
    REQUIRE(server.waitFor([&](const auto& reqs) {
        int matches = 0;
        for (const auto& r : reqs)
            if (r.path == "/new" && r.start == seekTarget) ++matches;
        return matches >= 1;
    }));
    const auto deadline = std::chrono::steady_clock::now() + 4s;
    while (avio.grantRenewals() == 0 && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(5ms);
    REQUIRE(avio.grantRenewals() == 1);
    CHECK(avio.grantGeneration() == 2);
    CHECK(renewal.count() == 1); // the same renewal operation, never cancelled/restarted
    std::vector<uint8_t> buf(4096);
    const int got = avio_read(avio.context(), buf.data(), (int)buf.size());
    REQUIRE(got == (int)buf.size());
    for (uint8_t byte : buf) CHECK(byte == 0x55);
}

TEST_CASE("live renewal: renewal never extends the one 20s refill deadline") {
    LiveServer server;
    REQUIRE(server.start());
    FakeClock clock;
    RenewalRecorder renewal;
    auto control = std::make_shared<player::RangeAvio::DirectPlayTransportControl>();
    control->setClock([&] { return clock.now(); });
    control->setRenewalRequest([&](uint64_t a, uint64_t old) { renewal.record(a, old); });
    const int64_t started = clock.now();
    control->beginRefillDeadline(started);
    // TTL 24s => conservative lead min(5s, 6s) = 5s => renewal due at 19s.
    auto exp = baseExpectations(server, control, 24 * kSecNs);
    exp.renewalLeadNs = 5 * kSecNs;
    player::RangeAvio avio;
    std::string err;
    REQUIRE(avio.open(exp.mediaUrl, err, player::RangeAvio::RangePolicy::Strict, &exp));
    clock.set(started + 19 * kSecNs + 100LL * 1000 * 1000);
    REQUIRE(renewal.waitFor());
    auto next = rotatedExpectations(server, exp, 24 * kSecNs);
    next.renewalLeadNs = 5 * kSecNs;
    REQUIRE(control->submitGrantRotation(7, 1, next));
    const auto rotatedDeadline = std::chrono::steady_clock::now() + 4s;
    while (avio.grantRenewals() == 0 && std::chrono::steady_clock::now() < rotatedDeadline)
        std::this_thread::sleep_for(5ms);
    REQUIRE(avio.grantRenewals() == 1);
    CHECK(avio.grantGeneration() == 2);
    // The deadline still wins at the exact 20s boundary; rotation bought no time.
    clock.set(started + 20 * kSecNs);
    const auto deadline = std::chrono::steady_clock::now() + 4s;
    while (!avio.grantTerminalFailure() && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(5ms);
    REQUIRE(avio.grantTerminalFailure());
    CHECK(avio.grantFailureReason() == "REFILL_TIMEOUT");
    CHECK(control->status().reasonCode == "REFILL_TIMEOUT");
    CHECK(control->refillDeadlineNs() == started + 20 * kSecNs);
    std::vector<uint8_t> buf(1024);
    CHECK(avio_read(avio.context(), buf.data(), (int)buf.size()) == AVERROR(EIO));
}

TEST_CASE("live renewal: stale renewal candidate and failure events are ignored") {
    LiveServer server;
    REQUIRE(server.start());
    FakeClock clock;
    RenewalRecorder renewal;
    auto control = std::make_shared<player::RangeAvio::DirectPlayTransportControl>();
    control->setClock([&] { return clock.now(); });
    control->setRenewalRequest([&](uint64_t a, uint64_t old) { renewal.record(a, old); });
    auto exp = baseExpectations(server, control, 100 * kSecNs);
    player::RangeAvio avio;
    std::string err;
    REQUIRE(avio.open(exp.mediaUrl, err, player::RangeAvio::RangePolicy::Strict, &exp));
    clock.advance(96 * kSecNs);
    REQUIRE(renewal.waitFor());
    // Wrong attempt/old generation first: stale and ignored.
    auto wrong = rotatedExpectations(server, exp, 100 * kSecNs);
    wrong.mediaUrl = server.newUrl();
    control->submitGrantRotation(99, 1, wrong);
    control->submitRenewalFailure(7, 555, "VALIDATOR_CHANGED", "stale");
    std::this_thread::sleep_for(30ms);
    CHECK(avio.grantGeneration() == 1);
    CHECK_FALSE(avio.grantTerminalFailure());
    auto next = rotatedExpectations(server, exp, 100 * kSecNs);
    REQUIRE(control->submitGrantRotation(7, 1, next));
    const auto deadline = std::chrono::steady_clock::now() + 4s;
    while (avio.grantRenewals() == 0 && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(5ms);
    REQUIRE(avio.grantRenewals() == 1);
    CHECK(avio.grantGeneration() == 2);
}

#endif // SILO_HAVE_FFMPEG && SILO_HAVE_LIBCURL
