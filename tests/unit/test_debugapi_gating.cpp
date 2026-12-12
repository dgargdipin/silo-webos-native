#include <doctest.h>

#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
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
std::string httpRequest(uint16_t port, const std::string& req) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return "";
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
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
        if (n <= 0) break;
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
    srv.setKeyHandler([&](const std::string& k) {
        std::lock_guard<std::mutex> lk(lastKeyMutex);
        lastKey = k;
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
    { std::lock_guard<std::mutex> lk(lastKeyMutex); CHECK(lastKey == "enter"); }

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
