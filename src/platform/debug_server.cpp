#include "debug_server.hpp"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <httplib/httplib.h>
#include <memory>
#include <nlohmann/json.hpp>
#include <utility>

#include "media/redact.hpp"
#include "platform/remote_input.hpp"

namespace debugapi {

struct Server::Impl {
    httplib::Server svr; // cpp-httplib 0.14.3 (vendored, third_party/httplib)
};

namespace {

using namespace std::chrono_literals;
constexpr auto kShotDeadline = 2000ms; // frame thread must service a capture
// Nothing on the debug API takes a body bigger than a source URI, so a large
// body is rejected before it is parsed (bounded work per request).
constexpr std::size_t kMaxRequestBytes = 4096;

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

// Refusal text is returned to the caller, so it never carries a raw URI.
std::string safeError(const std::string& error, const char* fallback) {
    return media::redactText(error.empty() ? std::string(fallback) : error);
}

bool knownCommandState(const std::string& state) {
    return state == "pending" || state == "applied" || state == "rejected" ||
           state == "cancelled" || state == "expired" || state == "session-only";
}

// Digits only, no sign/space, and no unsigned overflow.
bool parseCommandId(const std::string& raw, std::uint64_t& id) {
    if (raw.empty() || raw.size() > 20) return false;
    std::uint64_t value = 0;
    for (char c : raw) {
        if (c < '0' || c > '9') return false;
        const std::uint64_t digit = static_cast<std::uint64_t>(c - '0');
        if (value > (UINT64_MAX - digit) / 10) return false;
        value = value * 10 + digit;
    }
    id = value;
    return true;
}

// routeGeneration is only reported when the provider actually observed one;
// absent/garbage stays an explicit JSON null instead of an invented 0.
nlohmann::json routeGenerationJson(const nlohmann::json& result) {
    const auto it = result.find("routeGeneration");
    if (it == result.end()) return nullptr;
    if (it->is_number_unsigned()) return it->get<std::uint64_t>();
    if (it->is_number_integer()) {
        const long long value = it->get<long long>();
        if (value >= 0) return static_cast<std::uint64_t>(value);
    }
    return nullptr;
}

std::string resultError(const nlohmann::json& result) {
    const auto it = result.find("error");
    return it != result.end() && it->is_string() ? it->get<std::string>() : std::string();
}

std::string resultState(const nlohmann::json& result) {
    const auto it = result.find("state");
    return it != result.end() && it->is_string() ? it->get<std::string>() : std::string();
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
        if (req.body.size() > kMaxRequestBytes) {
            res.status = 400;
            res.set_content("{\"error\":\"body too large\"}", "application/json");
            return;
        }
        try {
            const nlohmann::json body = nlohmann::json::parse(req.body);
            if (body.is_object()) key = body.value("key", "");
        } catch (const std::exception&) {
            key.clear();
        }
        const auto parsed = platform::parseRemoteKey(key);
        if (!parsed) {
            res.status = 400;
            res.set_content("{\"error\":\"bad key\"}", "application/json");
            return;
        }
        // Acceptance means queued by the frame-owned handler, never applied.
        // There is exactly one admission function; without it /input refuses.
        if (!keySubmitHandler_) {
            res.status = 503;
            res.set_content("{\"error\":\"input not admitted\"}", "application/json");
            return;
        }
        const CommandAck ack = keySubmitHandler_(*parsed);
        if (!ack.accepted || ack.id == 0) {
            res.status = 503;
            res.set_content(nlohmann::json{{"error", safeError(ack.error, "input not accepted")}}
                                .dump(),
                            "application/json");
            return;
        }
        recordAdmission(ack.id);
        logLine("input: " + key); // key names only, never a payload
        res.set_content(nlohmann::json{{"queued", true}, {"id", ack.id}, {"key", key}}.dump(),
                        "application/json");
    });

    svr.Post("/sources", [this](const httplib::Request& req, httplib::Response& res) {
        InflightGuard guard(this);
        auto reject = [&res](const char* why) {
            res.status = 400;
            res.set_content(nlohmann::json{{"error", why}}.dump(), "application/json");
        };
        if (req.body.size() > kMaxRequestBytes) return reject("body too large");
        nlohmann::json body;
        try {
            body = nlohmann::json::parse(req.body);
        } catch (const std::exception&) {
            return reject("bad body");
        }
        if (!body.is_object()) return reject("bad body");
        const bool hasUrl = body.contains("url");
        const bool hasRemove = body.contains("remove");
        // Ambiguous (both) and empty (neither) documents are refused, as are
        // fields this endpoint does not define.
        if (hasUrl == hasRemove) return reject("exactly one of url/remove required");
        for (auto it = body.begin(); it != body.end(); ++it)
            if (it.key() != "url" && it.key() != "remove") return reject("unknown field");
        const nlohmann::json& field = body[hasUrl ? "url" : "remove"];
        if (!field.is_string()) return reject("url must be a string");
        const std::string payload = field.get<std::string>();
        if (payload.empty()) return reject("missing url");
        if (!sourceHandler_) {
            res.status = 503;
            res.set_content("{\"error\":\"source command not accepted\"}", "application/json");
            return;
        }
        const CommandAck ack = sourceHandler_(payload, hasUrl);
        if (!ack.accepted || ack.id == 0) {
            res.status = 503;
            res.set_content(nlohmann::json{{"error", safeError(ack.error, "not accepted")}}.dump(),
                            "application/json");
            return;
        }
        // Admission only; the frame thread applies and records the result.
        recordAdmission(ack.id);
        logLine(std::string("sources: ") + (hasUrl ? "add queued" : "remove queued"));
        res.status = 202;
        res.set_content(nlohmann::json{{"queued", true}, {"id", ack.id}}.dump(),
                        "application/json");
    });

    svr.Get(R"(/commands/([^/]+))", [this](const httplib::Request& req, httplib::Response& res) {
        InflightGuard guard(this);
        std::uint64_t id = 0;
        if (!parseCommandId(req.matches[1].str(), id)) {
            res.status = 400;
            res.set_content("{\"error\":\"bad command id\"}", "application/json");
            return;
        }
        nlohmann::json result;
        bool haveResult = false;
        if (commandLookup_) {
            const std::string body = commandLookup_(id);
            if (!body.empty()) {
                try {
                    result = nlohmann::json::parse(body);
                    haveResult = result.is_object();
                } catch (const std::exception&) {
                }
            }
        }
        const bool known = admissionKnown(id);
        std::string state = haveResult ? resultState(result) : std::string();
        if (state == "idle") state = "pending"; // admitted, not applied
        // "idle" is an admitted-but-unapplied command: still in progress. Any
        // other unrecognised state is a protocol bug, answered "unknown" so a
        // client never polls forever on a false pending.
        if (state == "idle") state = "pending";
        else if (!knownCommandState(state)) state = "unknown";
        // An "expired" result for an id this server never admitted is not
        // evidence the id existed: answer unknown instead of confirming it.
        if (haveResult && state == "expired" && !known) haveResult = false;
        if (!haveResult && !known) {
            res.status = 404;
            res.set_content("{\"error\":\"unknown command\"}", "application/json");
            return;
        }
        nlohmann::json out = {{"id", id}, {"state", state}};
        out["routeGeneration"] = haveResult ? routeGenerationJson(result) : nlohmann::json(nullptr);
        // Provider errors can quote a rejected URI; redact before answering.
        out["error"] = media::redactText(haveResult ? resultError(result) : std::string());
        res.set_content(out.dump(), "application/json");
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

void Server::recordAdmission(std::uint64_t id) {
    std::lock_guard<std::mutex> lk(admissionMutex_);
    const auto now = std::chrono::steady_clock::now();
    while (!admissions_.empty() &&
           (admissions_.size() >= kMaxRetainedCommands ||
            now - admissions_.front().at >= cfg_.commandRetention))
        admissions_.pop_front(); // oldest first: bounded and age-expired
    admissions_.push_back(Admission{id, now});
}

bool Server::admissionKnown(std::uint64_t id) {
    std::lock_guard<std::mutex> lk(admissionMutex_);
    const auto now = std::chrono::steady_clock::now();
    while (!admissions_.empty() && now - admissions_.front().at >= cfg_.commandRetention)
        admissions_.pop_front();
    for (const Admission& admission : admissions_)
        if (admission.id == id) return true;
    return false;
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
    // Nullable on purpose: an unknown fact is null, never a comfortable zero.
    json chapter = nullptr;
    if (s.ui.chapter)
        chapter = json{{"count", s.ui.chapter->count},
                       {"currentIndex", s.ui.chapter->currentIndex
                                            ? json(*s.ui.chapter->currentIndex)
                                            : json(nullptr)},
                       {"requestedIndex", s.ui.chapter->requestedIndex
                                              ? json(*s.ui.chapter->requestedIndex)
                                              : json(nullptr)}};
    json out = {{"route", s.route},
                {"focusedElement", s.focusedElement},
                {"elements", elements},
                {"player", player},
                {"log", lines},
                {"resume",
                 {{"identityKnown", s.resume.identityKnown},
                  {"offeredPositionNs", s.resume.offeredPositionNs
                                            ? json(*s.resume.offeredPositionNs)
                                            : json(nullptr)},
                  {"decision", s.resume.decision ? json(*s.resume.decision) : json(nullptr)},
                  {"watched", s.resume.watched}}},
                {"ui",
                 {{"chapter", std::move(chapter)}, {"hud", {{"visible", s.ui.hudVisible}, {"menu", s.ui.hudMenu}}}}},
                {"font",
                 {{"backend", s.font.backend},
                  {"fallbackReason", s.font.fallbackReason ? json(*s.font.fallbackReason)
                                                           : json(nullptr)}}},
                // Backward-compatible Task 5 fields.
                {"state", s.state},
                {"width", s.width},
                {"height", s.height},
                {"frames", s.frames},
                {"presentErrors", s.presentErrors}};
    return out.dump();
}

} // namespace debugapi
