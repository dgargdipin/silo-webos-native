#include <doctest.h>
#include <nlohmann/json.hpp>

#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <ifaddrs.h>
#include <mutex>
#include <netinet/in.h>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include "platform/debug_server.hpp"

namespace {

std::string writeTemp(const std::string& dir, const char* name, const char* content) {
    std::string path = dir + "/" + name;
    std::ofstream(path) << content;
    return path;
}

std::string makeTempDir() {
    char tmpl[] = "/tmp/silo-debugapi-XXXXXX";
    char* d = mkdtemp(tmpl);
    return d ? d : "";
}

// Minimal HTTP client: sends one request, reads until close/timeout.
// timedOut is set only when the read ended on the socket timeout: that is a
// transport artifact (the caller may retry it), unlike a complete response
// with an error status or a malformed body.
std::string httpRequestTo(const char* hostIp, uint16_t port, const std::string& req,
                          bool* timedOut = nullptr) {
    if (timedOut) *timedOut = false;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return "";
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    inet_pton(AF_INET, hostIp, &addr.sin_addr);
    if (connect(fd, (sockaddr*)&addr, sizeof(addr)) != 0) { close(fd); return "CONNECT-FAILED"; }
    size_t off = 0;
    while (off < req.size()) {
        ssize_t n = send(fd, req.data() + off, req.size() - off, 0);
        if (n <= 0) break;
        off += (size_t)n;
    }
    std::string resp;
    char buf[4096];
    struct timeval tv{5, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    for (;;) {
        ssize_t n = recv(fd, buf, sizeof(buf), 0);
        if (n < 0) {
            if (timedOut && (errno == EAGAIN || errno == EWOULDBLOCK)) *timedOut = true;
            break;
        }
        if (n == 0) break;
        resp.append(buf, (size_t)n);
        if (resp.find("\r\n\r\n") != std::string::npos) {
            size_t result = resp.find("\r\n\r\n") + 4;
            auto cl = resp.find("Content-Length:");
            if (cl != std::string::npos) {
                size_t len = (size_t)std::stoul(resp.substr(cl + 15));
                if (resp.size() - result >= len) break;
            }
        }
    }
    close(fd);
    return resp;
}

std::string httpRequest(uint16_t port, const std::string& req, bool* timedOut = nullptr) {
    return httpRequestTo("127.0.0.1", port, req, timedOut);
}

// First non-loopback IPv4 of this host (for LAN-bind socket tests), or "" .
std::string hostNonLoopbackIPv4() {
    ifaddrs* list = nullptr;
    if (getifaddrs(&list) != 0) return "";
    std::string found;
    for (ifaddrs* p = list; p && found.empty(); p = p->ifa_next) {
        if (!p->ifa_addr || p->ifa_addr->sa_family != AF_INET) continue;
        char buf[INET_ADDRSTRLEN];
        auto* sin = (sockaddr_in*)p->ifa_addr;
        inet_ntop(AF_INET, &sin->sin_addr, buf, sizeof(buf));
        if (std::strncmp(buf, "127.", 4) != 0) found = buf;
    }
    freeifaddrs(list);
    return found;
}

int statusOf(const std::string& resp) {
    if (resp.size() < 12 || resp.rfind("HTTP/", 0) != 0) return -1;
    return std::atoi(resp.c_str() + 9);
}

std::string header(const std::string& req, const std::string& token) {
    // token empty -> no auth header
    if (token.empty()) return req;
    size_t p = req.find("\r\n\r\n");
    return req.substr(0, p) + "\r\nAuthorization: Bearer " + token + req.substr(p);
}

debugapi::State helloState() {
    debugapi::State s;
    s.route = "hello";
    s.focusedElement = "hello-root";
    s.state = "hello";
    s.width = 1920;
    s.height = 1080;
    s.frames = 42;
    s.presentErrors = 0;
    s.elements = {{"surface", "hello", "hello", 0, 0, 1920, 1080, true}};
    return s;
}

} // namespace

TEST_CASE("debugapi gating: no flag file -> server not started") {
    std::string dir = makeTempDir();
    REQUIRE_FALSE(dir.empty());
    std::string flag = dir + "/missing.flag"; // never created
    std::string tok = writeTemp(dir, "token", "sekrit\n");
    debugapi::Config cfg = debugapi::loadConfig(flag, tok, dir + "/lan.flag", 0);
    CHECK_FALSE(cfg.enabled);
    debugapi::Server srv;
    CHECK_FALSE(srv.start(cfg));
    CHECK_FALSE(srv.running());
}

TEST_CASE("debugapi gating: flag without token -> not started (fail closed)") {
    std::string dir = makeTempDir();
    REQUIRE_FALSE(dir.empty());
    std::string flag = writeTemp(dir, "on", "");
    debugapi::Config cfg = debugapi::loadConfig(flag, dir + "/no-token", dir + "/lan.flag", 0);
    CHECK_FALSE(cfg.enabled);
    debugapi::Server srv;
    CHECK_FALSE(srv.start(cfg));
    CHECK_FALSE(srv.running());
}

TEST_CASE("debugapi: flag+token -> /state 200 with focusedElement; wrong token -> 401") {
    debugapi::Config cfg;
    cfg.enabled = true;
    cfg.token = "sekrit";
    cfg.port = 0; // ephemeral
    std::string lastKey;
    std::mutex lastKeyMutex;
    debugapi::Server srv;
    srv.setStateProvider(&helloState);
    srv.setKeySubmitHandler([&](ui::RemoteKey k) {
        std::lock_guard<std::mutex> lk(lastKeyMutex);
        lastKey = std::to_string(static_cast<int>(k));
        debugapi::Server::CommandAck ack;
        ack.accepted = true;
        ack.id = 4;
        return ack;
    });
    REQUIRE(srv.start(cfg));
    CHECK(srv.running());
    CHECK(srv.port() != 0);

    std::string ok = httpRequest(srv.port(), header("GET /state HTTP/1.1\r\nHost: x\r\n\r\n", "sekrit"));
    CHECK(statusOf(ok) == 200);
    CHECK(ok.find("\"focusedElement\":\"hello-root\"") != std::string::npos);
    CHECK(ok.find("\"route\":\"hello\"") != std::string::npos);
    CHECK(ok.find("\"elements\":[") != std::string::npos);
    CHECK(ok.find("\"player\":") != std::string::npos);
    CHECK(ok.find("\"log\":[") != std::string::npos);
    // Backward-compatible Task 5 fields.
    CHECK(ok.find("\"state\":\"hello\"") != std::string::npos);
    CHECK(ok.find("\"frames\":42") != std::string::npos);
    CHECK(ok.find("\"presentErrors\":0") != std::string::npos);

    std::string bad = httpRequest(srv.port(), header("GET /state HTTP/1.1\r\nHost: x\r\n\r\n", "wrong"));
    CHECK(statusOf(bad) == 401);
    std::string none = httpRequest(srv.port(), "GET /state HTTP/1.1\r\nHost: x\r\n\r\n");
    CHECK(statusOf(none) == 401);

    // /input: valid key routes to handler, echoed, and logged into /state.log.
    std::string body = "{\"key\":\"enter\"}";
    std::string inReq = "POST /input HTTP/1.1\r\nHost: x\r\nContent-Length: " +
                        std::to_string(body.size()) + "\r\n\r\n" + body;
    std::string inResp = httpRequest(srv.port(), header(inReq, "sekrit"));
    CHECK(statusOf(inResp) == 200);
    CHECK(inResp.find("\"key\":\"enter\"") != std::string::npos);
    { std::lock_guard<std::mutex> lk(lastKeyMutex); CHECK(lastKey == std::to_string(static_cast<int>(ui::RemoteKey::Enter))); }

    std::string after = httpRequest(srv.port(), header("GET /state HTTP/1.1\r\nHost: x\r\n\r\n", "sekrit"));
    CHECK(after.find("input: enter") != std::string::npos);

    // Bad key -> 400.
    std::string badBody = "{\"key\":\"explode\"}";
    std::string badReq = "POST /input HTTP/1.1\r\nHost: x\r\nContent-Length: " +
                         std::to_string(badBody.size()) + "\r\n\r\n" + badBody;
    CHECK(statusOf(httpRequest(srv.port(), header(badReq, "sekrit"))) == 400);
    srv.stop();
    CHECK_FALSE(srv.running());
}

TEST_CASE("debugapi: /screenshot via frame-thread serviceScreenshot") {
    debugapi::Config cfg;
    cfg.enabled = true;
    cfg.token = "t";
    cfg.port = 0;
    debugapi::Server srv;
    const std::string fakePng = "\x89PNG\r\n\x1a\nFAKE";
    srv.setScreenshotProvider([&](std::string& out) { out = fakePng; return true; });
    std::atomic<bool> stop{false};
    std::thread svc([&] {
        while (!stop.load()) {
            srv.serviceScreenshot();
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    });
    REQUIRE(srv.start(cfg));
    std::string resp = httpRequest(srv.port(), header("GET /screenshot HTTP/1.1\r\nHost: x\r\n\r\n", "t"));
    stop = true;
    svc.join();
    CHECK(statusOf(resp) == 200);
    CHECK(resp.find(fakePng) != std::string::npos);
    srv.stop();
}

TEST_CASE("debugapi gating: LAN bind requires second flag") {
    std::string dir = makeTempDir();
    REQUIRE_FALSE(dir.empty());
    std::string flag = writeTemp(dir, "on", "");
    std::string tok = writeTemp(dir, "token", "sekrit");
    // No lan flag file -> lan=false even though token is set.
    debugapi::Config cfg = debugapi::loadConfig(flag, tok, dir + "/lan.flag", 0);
    CHECK(cfg.enabled);
    CHECK_FALSE(cfg.lan);
    CHECK_FALSE(cfg.bindAny());
    // Second flag present -> lan bind allowed.
    writeTemp(dir, "lan.flag", "");
    debugapi::Config cfg2 = debugapi::loadConfig(flag, tok, dir + "/lan.flag", 0);
    CHECK(cfg2.lan);
    CHECK(cfg2.bindAny());

    // Server-level: start() must refuse lan bind when token empty (fail closed
    // already) and must bind loopback-only when lan=false: connecting via a
    // non-loopback local address must fail while 127.0.0.1 works. Use the
    // host's primary IPv4 if discoverable via connect-less probe: bind check
    // is covered by cfg.bindAny above; here just prove loopback serving works
    // with lan=false config.
    debugapi::Server srv;
    REQUIRE(srv.start(cfg));
    std::string resp = httpRequest(srv.port(), header("GET /state HTTP/1.1\r\nHost: x\r\n\r\n", "sekrit"));
    CHECK(statusOf(resp) == 200);
    srv.stop();
}

TEST_CASE("debugapi gating: env-only enablement does NOT start server (round 1)") {
    // Restore prior env on exit (other cases share this process).
    const char* names[] = {"SILO_DEBUG", "SILO_DEBUG_TOKEN", "SILO_DEBUG_LAN"};
    struct Saved { const char* name; const char* value; } saved[3];
    for (int i = 0; i < 3; ++i) saved[i] = {names[i], std::getenv(names[i])};
    setenv("SILO_DEBUG", "1", 1);
    setenv("SILO_DEBUG_TOKEN", "sekrit", 1);
    setenv("SILO_DEBUG_LAN", "1", 1);

    std::string dir = makeTempDir();
    REQUIRE_FALSE(dir.empty());
    // No flag/token/lan files at all: env must not substitute for any of them.
    debugapi::Config cfg = debugapi::loadConfig(dir + "/missing.flag", dir + "/missing.token",
                                                dir + "/missing.lan", 0);
    CHECK_FALSE(cfg.enabled);
    CHECK(cfg.token.empty());
    CHECK_FALSE(cfg.lan);
    CHECK_FALSE(cfg.bindAny());
    debugapi::Server srv;
    CHECK_FALSE(srv.start(cfg));
    CHECK_FALSE(srv.running());

    for (auto& s : saved) (s.value ? setenv(s.name, s.value, 1) : unsetenv(s.name));
}

TEST_CASE("debugapi: LAN bind socket-tested via non-loopback IPv4") {
    std::string hostIp = hostNonLoopbackIPv4();
    if (hostIp.empty()) { WARN("no non-loopback IPv4 on this host; LAN socket test skipped"); return; }
    std::string req = "GET /state HTTP/1.1\r\nHost: x\r\n\r\n";

    // lan=false: loopback only -> non-loopback connect refused, loopback 200.
    debugapi::Config loopCfg;
    loopCfg.enabled = true; loopCfg.token = "sekrit"; loopCfg.lan = false; loopCfg.port = 0;
    debugapi::Server srvLoop;
    REQUIRE(srvLoop.start(loopCfg));
    CHECK(statusOf(httpRequestTo(hostIp.c_str(), srvLoop.port(), header(req, "sekrit"))) == -1);
    CHECK(statusOf(httpRequest(srvLoop.port(), header(req, "sekrit"))) == 200);
    srvLoop.stop();

    // lan=true + token: non-loopback answers 200 with token, 401 without.
    debugapi::Config lanCfg = loopCfg;
    lanCfg.lan = true;
    debugapi::Server srvLan;
    REQUIRE(srvLan.start(lanCfg));
    CHECK(statusOf(httpRequestTo(hostIp.c_str(), srvLan.port(), header(req, "sekrit"))) == 200);
    CHECK(statusOf(httpRequestTo(hostIp.c_str(), srvLan.port(), header(req, "wrong"))) == 401);
    srvLan.stop();
}

TEST_CASE("debugapi: superseded /screenshot request gets 503, never stale PNG") {
    debugapi::Config cfg;
    cfg.enabled = true; cfg.token = "t"; cfg.port = 0;
    debugapi::Server srv;
    std::atomic<int> captures{0};
    srv.setScreenshotProvider([&](std::string& out) {
        out = "PNG-" + std::to_string(++captures);
        return true;
    });
    REQUIRE(srv.start(cfg));
    std::string req = header("GET /screenshot HTTP/1.1\r\nHost: x\r\n\r\n", "t");
    std::string respA, respB;
    std::thread a([&] { respA = httpRequest(srv.port(), req); });
    std::this_thread::sleep_for(std::chrono::milliseconds(200)); // A pending (gen 1)
    std::thread b([&] { respB = httpRequest(srv.port(), req); });
    std::this_thread::sleep_for(std::chrono::milliseconds(200)); // B supersedes (gen 2)
    std::atomic<bool> stopSvc{false}; // only now service: captures once, for B
    std::thread svc([&] {
        while (!stopSvc.load()) {
            srv.serviceScreenshot();
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    });
    b.join();
    a.join(); // A times out at its 2 s deadline without receiving B's PNG
    stopSvc = true;
    svc.join();
    CHECK(statusOf(respB) == 200);
    CHECK(respB.find("PNG-1") != std::string::npos);
    CHECK(statusOf(respA) == 503);
    CHECK(captures.load() == 1);
    srv.stop();
}

TEST_CASE("debugapi: stop() drains in-flight handler before returning") {
    debugapi::Config cfg;
    cfg.enabled = true; cfg.token = "t"; cfg.port = 0;
    debugapi::Server srv;
    std::atomic<bool> release{false};
    srv.setStateProvider([&] {
        while (!release.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        return helloState();
    });
    REQUIRE(srv.start(cfg));
    std::string resp;
    std::thread client([&] { resp = httpRequest(srv.port(), header("GET /state HTTP/1.1\r\nHost: x\r\n\r\n", "t")); });
    std::this_thread::sleep_for(std::chrono::milliseconds(300)); // handler blocked in provider
    std::atomic<bool> stopped{false};
    std::thread stopper([&] { srv.stop(); stopped = true; });
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    CHECK_FALSE(stopped.load()); // drain: stop waits for the handler
    release = true;
    stopper.join();
    client.join();
    CHECK(stopped.load());
    CHECK(statusOf(resp) == 200);
    CHECK_FALSE(srv.running());
}

TEST_CASE("debugapi: concurrent /state polls during publishState are race-free") {
    // P0.2 host gate: the frame thread publishes immutable snapshots while
    // several HTTP workers poll. Build with -DSILO_SANITIZE=thread to check it.
    debugapi::Config cfg;
    cfg.enabled = true; cfg.token = "t"; cfg.port = 0;
    debugapi::Server srv;
    REQUIRE(srv.start(cfg));
    // Publish one valid snapshot synchronously before any poller starts: the
    // default empty player ("{}") is not a state a poller may receive as the
    // first answer, and the publisher thread alone races the first poll.
    {
        debugapi::State first = helloState();
        first.player = "{\"frameReady\":0}";
        srv.publishState(std::move(first));
    }
    std::atomic<bool> stop{false};
    std::thread publisher([&] {
        uint64_t n = 0;
        while (!stop.load()) {
            debugapi::State s = helloState();
            s.frames = ++n;
            s.player = std::string("{\"frameReady\":") + std::to_string(n) + "}";
            s.log = {"tick " + std::to_string(n)};
            srv.publishState(std::move(s));
        }
    });
    std::atomic<int> ok{0}, bad{0};
    // A substring match is not a state: the body must parse as JSON and carry
    // the fields the publisher wrote, so a malformed body containing
    // "player":{ cannot pass as a good poll.
    auto validState = [](const std::string& resp) {
        if (statusOf(resp) != 200) return false;
        size_t body = resp.find("\r\n\r\n");
        if (body == std::string::npos) return false;
        try {
            auto j = nlohmann::json::parse(resp.substr(body + 4));
            return j.is_object() && j.value("route", "") == "hello"
                   && j.contains("player") && j["player"].is_object()
                   && j["player"].contains("frameReady");
        } catch (const nlohmann::json::exception&) {
            return false;
        }
    };
    CHECK_FALSE(validState("HTTP/1.1 200 OK\r\n\r\n{\"player\":{"));
    CHECK_FALSE(validState("HTTP/1.1 200 OK\r\n\r\n{\"route\":\"hello\",\"player\":{}}"));
    CHECK(validState("HTTP/1.1 200 OK\r\n\r\n{\"route\":\"hello\",\"player\":{\"frameReady\":1}}"));
    std::vector<std::thread> pollers;
    for (int i = 0; i < 4; ++i)
        pollers.emplace_back([&] {
            for (int k = 0; k < 20; ++k) {
                // Retry only a transport timeout: under Valgrind the whole
                // suite runs ~30x slower, and a single socket timeout is a
                // harness artifact, not a publication race. An HTTP error
                // status or a malformed body is a real failure and is never
                // retried -- that would mask it.
                bool good = false;
                std::string last;
                for (int attempt = 0; attempt < 3 && !good; ++attempt) {
                    bool timedOut = false;
                    last = httpRequest(srv.port(), header("GET /state HTTP/1.1\r\nHost: x\r\n\r\n", "t"), &timedOut);
                    if (timedOut) continue;
                    good = validState(last);
                    break;
                }
                if (good) ok++;
                else {
                    std::fprintf(stderr, "BAD /state response: %.200s\n", last.c_str());
                    bad++;
                }
            }
        });
    for (auto& t : pollers) t.join();
    stop = true;
    publisher.join();
    CHECK(bad.load() == 0);
    CHECK(ok.load() == 80);
    srv.stop();
}


TEST_CASE("debugapi: typed remote state composes on the reader without frame JSON dumping") {
    debugapi::Config cfg;
    cfg.enabled = true; cfg.token = "t"; cfg.port = 0;
    debugapi::Server srv;
    debugapi::State st = helloState();
    st.player = "{\"schemaVersion\":1,\"session\":{\"attempt\":9}}";
    st.remote.present = true;
    st.remote.rawEvents = 11;
    st.remote.semanticEvents = 7;
    st.remote.keyboardEnters = 3;
    st.remote.keyboardLeaves = 2;
    st.remote.keyboardOtherSurface = 1;
    st.remote.seats = 2;
    st.remote.keyboards = 2;
    st.remote.lastKeySeat = 1;
    st.remote.keyMask = 0xFFFFFFFFu;
    st.remote.keyboardPresent = true;
    st.remote.recentCodes = {103, 28};
    st.qaRefusal = "qa gate refused";
    srv.publishState(std::move(st));
    REQUIRE(srv.start(cfg));
    const std::string resp =
        httpRequest(srv.port(), header("GET /state HTTP/1.1\r\nHost: x\r\n\r\n", "t"));
    REQUIRE(statusOf(resp) == 200);
    const size_t body = resp.find("\r\n\r\n");
    REQUIRE(body != std::string::npos);
    const auto j = nlohmann::json::parse(resp.substr(body + 4));
    CHECK(j["player"]["schemaVersion"] == 1);
    CHECK(j["player"]["session"]["attempt"] == 9);
    CHECK(j["player"]["remote"]["rawEvents"] == 11);
    CHECK(j["player"]["remote"]["recentCodes"] == nlohmann::json::array({103, 28}));
    CHECK(j["player"]["qaRefusal"] == "qa gate refused");
    srv.stop();
}

TEST_CASE("debugapi: slow reader serialization never holds the frame publication lock") {
    debugapi::Config cfg;
    cfg.enabled = true; cfg.token = "t"; cfg.port = 0;
    debugapi::Server srv;
    std::atomic<bool> entered{false};
    std::atomic<bool> release{false};
    srv.setStateSerializeObserver([&] {
        entered = true;
        while (!release.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    });
    REQUIRE(srv.start(cfg));
    srv.publishState(helloState());
    std::string resp;
    std::thread reader([&] {
        resp = httpRequest(srv.port(), header("GET /state HTTP/1.1\r\nHost: x\r\n\r\n", "t"));
    });
    const auto waitDeadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!entered.load() && std::chrono::steady_clock::now() < waitDeadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    REQUIRE(entered.load());
    // The HTTP reader is inside slow serialization now; publication must swap
    // the immutable snapshot immediately instead of waiting on it.
    const auto started = std::chrono::steady_clock::now();
    for (int i = 0; i < 20; ++i) {
        debugapi::State next = helloState();
        next.frames = 1000 + static_cast<uint64_t>(i);
        srv.publishState(std::move(next));
    }
    const auto publishUs = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now() - started)
                               .count();
    CHECK(publishUs < 200);
    release = true;
    reader.join();
    CHECK(statusOf(resp) == 200);
    srv.stop();
}

TEST_CASE("debugapi: bounded stop cancels pending capture and times out slow handler") {
    SUBCASE("pending screenshot capture resolves promptly on requestStop") {
        debugapi::Config cfg;
        cfg.enabled = true; cfg.token = "t"; cfg.port = 0;
        debugapi::Server srv;
        std::atomic<bool> captured{false};
        srv.setScreenshotProvider([&](std::string& out) {
            captured = true;
            out = "PNG";
            return true;
        });
        REQUIRE(srv.start(cfg));
        std::string resp;
        std::thread client([&] {
            resp = httpRequest(srv.port(), header("GET /screenshot HTTP/1.1\r\nHost: x\r\n\r\n", "t"));
        });
        // Wait until the handler waits for a frame-thread capture.
        std::this_thread::sleep_for(std::chrono::milliseconds(80));
        const auto started = std::chrono::steady_clock::now();
        srv.requestStop();
        const auto requestMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::steady_clock::now() - started)
                                   .count();
        CHECK(requestMs < 100);
        client.join();
        const auto totalMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::steady_clock::now() - started)
                                 .count();
        CHECK(totalMs < 1000); // canceled before the 2 s capture deadline
        CHECK(statusOf(resp) == 503);
        CHECK_FALSE(captured.load());
        CHECK(srv.stopWithin(std::chrono::milliseconds(500)));
        CHECK_FALSE(srv.running());
    }
    SUBCASE("slow handler exceeds bounded budget, then completes within a later one") {
        debugapi::Config cfg;
        cfg.enabled = true; cfg.token = "t"; cfg.port = 0;
        debugapi::Server srv;
        std::atomic<bool> entered{false};
        std::atomic<bool> release{false};
        srv.setStateProvider([&] {
            entered = true;
            while (!release.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            return helloState();
        });
        REQUIRE(srv.start(cfg));
        std::string resp;
        std::thread client([&] {
            resp = httpRequest(srv.port(), header("GET /state HTTP/1.1\r\nHost: x\r\n\r\n", "t"));
        });
        const auto waitDeadline =
            std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (!entered.load() && std::chrono::steady_clock::now() < waitDeadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        REQUIRE(entered.load());
        const auto started = std::chrono::steady_clock::now();
        srv.requestStop();
        CHECK_FALSE(srv.stopSettled());
        const bool timedOut = !srv.stopWithin(std::chrono::milliseconds(80));
        CHECK(timedOut);
        const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::steady_clock::now() - started)
                                   .count();
        CHECK(elapsedMs < 500);
        CHECK_FALSE(srv.running());
        release = true;
        client.join();
        CHECK(statusOf(resp) == 200);
        CHECK(srv.stopWithin(std::chrono::milliseconds(1000)));
        CHECK(srv.stopSettled());
    }
}
