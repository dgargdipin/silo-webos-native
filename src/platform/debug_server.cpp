#include "debug_server.hpp"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <httplib/httplib.h>
#include <memory>
#include <nlohmann/json.hpp>
#include <utility>

#include "platform/remote_input.hpp"

namespace debugapi {

struct Server::Impl {
    httplib::Server svr; // cpp-httplib 0.14.3 (vendored, third_party/httplib)
};

namespace {

using namespace std::chrono_literals;
constexpr auto kShotDeadline = 2000ms; // frame thread must service a capture

std::string trim(const std::string& s) {
    size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return "";
    return s.substr(b, s.find_last_not_of(" \t\r\n") - b + 1);
}

bool fileExists(const std::string& path) {
    std::ifstream f(path);
    return f.good();
}

std::string readFileTrimmed(const std::string& path) {
    std::ifstream f(path);
    if (!f) return "";
    std::string all((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    return trim(all);
}

// Length check + XOR-accumulate compare: no early exit on the first
// mismatching byte, so a LAN peer cannot byte-by-byte timing-oracle the
// token. Not a cryptographic MAC — adequate for a debug gate whose token
// is also length-checked and never echoed.
bool tokenEq(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    unsigned diff = 0;
    for (size_t i = 0; i < a.size(); ++i) diff |= (unsigned char)a[i] ^ (unsigned char)b[i];
    return diff == 0;
}

std::string requestToken(const httplib::Request& req) {
    std::string auth = req.get_header_value("Authorization");
    std::string scheme = auth.substr(0, 6);
    for (char& c : scheme) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    if (auth.size() > 7 && scheme == "bearer" && (auth[6] == ' ' || auth[6] == '\t'))
        return trim(auth.substr(7));
    return trim(req.get_header_value("X-Debug-Token"));
}

} // namespace

Config loadConfig(const std::string& flagPath, const std::string& tokenPath,
                  const std::string& lanFlagPath, uint16_t port) {
    // Files only: no env substitution (inert by default).
    Config cfg;
    cfg.port = port;
    cfg.token = readFileTrimmed(tokenPath);
    cfg.lan = fileExists(lanFlagPath);
    cfg.enabled = fileExists(flagPath) && !cfg.token.empty(); // fail closed without a token
    return cfg;
}

Server::Server() = default;
Server::~Server() { stop(); }

Server::InflightGuard::InflightGuard(Server* s) : self_(s) { self_->enterHandler(); }
Server::InflightGuard::~InflightGuard() { self_->exitHandler(); }

void Server::enterHandler() {
    std::lock_guard<std::mutex> lk(inflightMutex_);
    ++inflight_;
}

void Server::exitHandler() {
    {
        std::lock_guard<std::mutex> lk(inflightMutex_);
        if (--inflight_ == 0) inflightCv_.notify_all();
    }
}

void Server::logLine(std::string line) {
    std::lock_guard<std::mutex> lk(logMutex_);
    log_.push_back(std::move(line));
    while (log_.size() > 50) log_.pop_front();
}

bool Server::start(const Config& cfg) {
    if (running_.load()) return false;
    if (!cfg.enabled || cfg.token.empty()) {
        std::fprintf(stderr, "silo-debug: not started (enabled=%d tokenSet=%d)\n",
                     (int)cfg.enabled, (int)!cfg.token.empty());
        return false;
    }
    cfg_ = cfg;
    impl_ = std::make_unique<Impl>();
    httplib::Server& svr = impl_->svr;

    // Bounded socket timeouts on httplib's worker threads: no connection
    // can stall a handler forever (the Task 5 poll() blocking deferred
    // minor is closed by this transport, not by hand-rolled polling).
    svr.set_read_timeout(3);
    svr.set_write_timeout(3);

    svr.set_pre_routing_handler(
        [this](const httplib::Request& req, httplib::Response& res) -> httplib::Server::HandlerResponse {
            if (tokenEq(requestToken(req), cfg_.token)) return httplib::Server::HandlerResponse::Unhandled;
            res.status = 401;
            res.set_content("{\"error\":\"bad token\"}", "application/json");
            return httplib::Server::HandlerResponse::Handled;
        });

    svr.Get("/state", [this](const httplib::Request&, httplib::Response& res) {
        InflightGuard guard(this);
        res.set_content(stateJson(), "application/json");
    });

    svr.Get("/screenshot", [this](const httplib::Request&, httplib::Response& res) {
        InflightGuard guard(this);
        std::string png;
        if (!captureViaFrameThread(png)) {
            res.status = 503;
            res.set_content("{\"error\":\"screenshot not serviced\"}", "application/json");
            return;
        }
        res.set_content(png, "image/png");
    });

    svr.Post("/input", [this](const httplib::Request& req, httplib::Response& res) {
        InflightGuard guard(this);
        std::string key;
        try {
            key = nlohmann::json::parse(req.body).value("key", "");
        } catch (const std::exception&) {
            key.clear();
        }
        const auto parsed = platform::parseRemoteKey(key);
        if (!parsed) {
            res.status = 400;
            res.set_content("{\"error\":\"bad key\"}", "application/json");
            return;
        }
        // Acceptance means queued by the frame-owned handler.
        if (!keyHandler_ || !keyHandler_(*parsed)) {
            res.status = 503;
            res.set_content("{\"error\":\"input not accepted\"}", "application/json");
            return;
        }
        logLine("input: " + key);
        res.set_content(nlohmann::json{{"ok", true}, {"key", key}}.dump(), "application/json");
    });

    svr.Post("/sources", [this](const httplib::Request& req, httplib::Response& res) {
        InflightGuard guard(this);
        std::string url, remove;
        try {
            const auto body = nlohmann::json::parse(req.body);
            url = body.value("url", "");
            remove = body.value("remove", "");
        } catch (const std::exception&) {
            res.status = 400;
            res.set_content("{\"error\":\"bad body\"}", "application/json");
            return;
        }
        const bool adding = remove.empty();
        const std::string payload = adding ? url : remove;
        if (!sourceHandler_ || payload.empty()) {
            res.status = 400;
            res.set_content("{\"error\":\"missing url\"}", "application/json");
            return;
        }
        const CommandAck ack = sourceHandler_(payload, adding);
        if (!ack.accepted) {
            res.status = 503;
            res.set_content(nlohmann::json{{"error", ack.error.empty() ? "not accepted" : ack.error}}
                                .dump(),
                            "application/json");
            return;
        }
        // Admission only; the frame thread applies and records the result.
        logLine(std::string("sources: ") + (adding ? "add queued" : "remove queued"));
        res.status = 202;
        res.set_content(nlohmann::json{{"queued", true}, {"id", ack.id}}.dump(),
                        "application/json");
    });

    svr.Get(R"(/commands/(\d+))", [this](const httplib::Request& req, httplib::Response& res) {
        InflightGuard guard(this);
        const std::uint64_t id = std::strtoull(req.matches[1].str().c_str(), nullptr, 10);
        const std::string body = commandLookup_ ? commandLookup_(id) : std::string();
        if (body.empty()) {
            res.status = 404;
            res.set_content("{\"error\":\"unknown command\"}", "application/json");
            return;
        }
        res.set_content(body, "application/json");
    });

    // 127.0.0.1 unless lan && tokenSet (bindAny).
    const char* host = cfg.bindAny() ? "0.0.0.0" : "127.0.0.1";
    int port = cfg.port == 0 ? svr.bind_to_any_port(host) : (svr.bind_to_port(host, cfg.port) ? cfg.port : -1);
    if (port < 0) {
        std::fprintf(stderr, "silo-debug: cannot bind %s:%u\n", host, cfg.port);
        impl_.reset();
        return false;
    }
    boundPort_ = (uint16_t)port;
    running_ = true;
    thread_ = std::thread([this] { impl_->svr.listen_after_bind(); });
    logLine("debugapi listening port " + std::to_string(boundPort_) + (cfg.bindAny() ? " (LAN)" : " (loopback)"));
    std::fprintf(stderr, "silo-debug: listening on port %u (%s)\n", boundPort_, cfg.bindAny() ? "LAN" : "loopback");
    return true;
}

void Server::stop() {
    if (!running_.exchange(false)) return;
    if (impl_) impl_->svr.stop();
    if (thread_.joinable()) thread_.join();
    { // drain in-flight handlers before impl_ dies (screenshot waits <=2 s)
        std::unique_lock<std::mutex> lk(inflightMutex_);
        inflightCv_.wait(lk, [&] { return inflight_ == 0; });
    }
    impl_.reset();
    logLine("debugapi stopped");
}

void Server::serviceScreenshot() {
    uint64_t gen = 0;
    {
        std::lock_guard<std::mutex> lk(shotMutex_);
        if (!shotPending_ || shotReady_) return;
        gen = shotPendingGen_;
    }
    if (!screenshotProvider_) return;
    std::string png;
    bool ok = screenshotProvider_(png); // frame thread: EGL-affine capture
    {
        std::lock_guard<std::mutex> lk(shotMutex_);
        if (!shotPending_ || shotPendingGen_ != gen) return; // superseded/timed out: discard
        shotPng_ = std::move(png);
        shotOk_ = ok;
        shotReadyGen_ = gen;
        shotReady_ = true;
    }
    shotCv_.notify_all();
}

bool Server::captureViaFrameThread(std::string& pngOut) {
    if (!screenshotProvider_) return false;
    uint64_t gen = 0;
    {
        std::lock_guard<std::mutex> lk(shotMutex_);
        gen = ++shotGen_;
        shotPendingGen_ = gen;
        shotPending_ = true;
        shotReady_ = false;
        shotOk_ = false;
        shotPng_.clear();
    }
    std::unique_lock<std::mutex> lk(shotMutex_);
    bool ready = shotCv_.wait_for(lk, kShotDeadline, [&] { return shotReady_ && shotReadyGen_ == gen; });
    bool ok = ready && shotOk_ && shotReadyGen_ == gen;
    if (ok) pngOut = shotPng_;
    if (shotPendingGen_ == gen) shotPending_ = false;
    if (shotReadyGen_ == gen) {
        shotReady_ = false;
        shotOk_ = false;
        shotPng_.clear();
    }
    return ok;
}

void Server::publishState(State state) {
    std::lock_guard<std::mutex> lock(stateMutex_);
    published_ = std::move(state);
}

std::string Server::stateJson() {
    State s;
    if (stateProvider_) {
        s = stateProvider_();
    } else {
        std::lock_guard<std::mutex> lock(stateMutex_);
        s = published_;
    }
    using nlohmann::json;
    json elements = json::array();
    for (const Element& e : s.elements) {
        elements.push_back({{"type", e.type},
                            {"id", e.id},
                            {"text", e.text},
                            {"rect", {{"x", e.x}, {"y", e.y}, {"w", e.w}, {"h", e.h}}},
                            {"visible", e.visible},
                            {"parentId", e.parentId ? json(*e.parentId) : json(nullptr)}});
    }
    json player = json::object();
    if (!s.player.empty()) {
        try { player = json::parse(s.player); } catch (const std::exception&) {}
    }
    json lines = json::array();
    for (const std::string& l : s.log) lines.push_back(l);
    {
        std::lock_guard<std::mutex> lk(logMutex_);
        for (const std::string& l : log_) lines.push_back(l);
    }
    while (lines.size() > 50) lines.erase(lines.begin());
    json out = {{"route", s.route},
                {"focusedElement", s.focusedElement},
                {"elements", elements},
                {"player", player},
                {"log", lines},
                // Backward-compatible Task 5 fields.
                {"state", s.state},
                {"width", s.width},
                {"height", s.height},
                {"frames", s.frames},
                {"presentErrors", s.presentErrors}};
    return out.dump();
}

} // namespace debugapi
