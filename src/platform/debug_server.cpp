#include "debug_server.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <httplib/httplib.h>
#include <memory>
#include <nlohmann/json.hpp>
#include <optional>
#include <utility>
#include <vector>

#include "media/redact.hpp"
#include "platform/diagnostics.hpp"
#include "platform/frame_metrics.hpp"
#include "platform/remote_input.hpp"

namespace debugapi {

struct Server::Impl {
    httplib::Server svr; // cpp-httplib 0.14.3 (vendored, third_party/httplib)
};

namespace {

using namespace std::chrono_literals;
constexpr auto kShotDeadline = 2000ms; // frame thread must service a capture
// /events bounds: a poller asks for a window, never for everything.
constexpr std::size_t kDefaultEventLimit = 256;
constexpr std::size_t kMaxEventLimit = 1024;
// /diagnostics bounds (Astra ruling 6): default 60 s, maximum 180 s, and the
// serialized response is capped so a report never becomes an unbounded copy.
constexpr int kDefaultDiagnosticsSeconds = 60;
constexpr int kMaxDiagnosticsSeconds = 180;
constexpr std::size_t kMaxDiagnosticsBytes = 2u * 1024u * 1024u;
constexpr int kDiagnosticsSchemaVersion = 1;
// Nothing on the debug API takes a body bigger than a source URI, so a large
// body is rejected before it is parsed (bounded work per request).
constexpr std::size_t kMaxRequestBytes = 4096;
constexpr std::size_t kMaxTextBytes = 2048; // matches ui::TextEntry::kMaxLength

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
           state == "cancelled" || state == "expired" || state == "session-only" ||
           state == "durability-uncertain" || state == "no-effect";
}

// The durability a command state carries, as the one fact a caller can trust
// when it reads a source mutation. It is derived from the state name, not from
// a provider flag: a provider cannot certify a session-only or uncertain
// mutation as stored. null means the state says nothing about storage (a key
// press, a cancelled or unknown command).
nlohmann::json commandDurable(const std::string& state) {
    if (state == "applied") return true;
    if (state == "session-only" || state == "durability-uncertain" || state == "rejected")
        return false;
    return nullptr;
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

// One event on the wire. Every field is a fact the recorder published; a fact
// that does not apply is null, never a comfortable zero. Nanosecond values are
// decimal strings so no consumer loses precision.
nlohmann::json eventJson(const platform::Recorder& recorder,
                         const platform::EventRecord& event) {
    using namespace platform;
    bool utcKnown = false;
    const std::int64_t utcMs = recorder.utcMsFor(static_cast<std::int64_t>(event.monoNs), &utcKnown);
    const auto nullable = [](std::uint64_t value) -> nlohmann::json {
        return value == 0 ? nlohmann::json(nullptr) : nlohmann::json(value);
    };
    const auto nullableSigned = [](std::int64_t value) -> nlohmann::json {
        return value == 0 ? nlohmann::json(nullptr) : nlohmann::json(value);
    };
    return nlohmann::json{
        {"seq", event.seq},
        {"monoNs", std::to_string(event.monoNs)},
        {"utcMs", utcKnown ? nlohmann::json(utcMs) : nlohmann::json(nullptr)},
        {"level", levelName(static_cast<Level>(event.level))},
        {"subsystem", subsystemName(static_cast<Subsystem>(event.subsystem))},
        {"code", eventCodeName(static_cast<EventCode>(event.code))},
        {"evidence", evidenceName(static_cast<Evidence>(event.evidence))},
        {"producer", producerName(static_cast<ProducerSlot>(event.producer))},
        {"routeBefore", routeName(static_cast<RouteId>(event.routeBefore))},
        {"routeAfter", routeName(static_cast<RouteId>(event.routeAfter))},
        {"framePhase", framePhaseName(static_cast<FramePhase>(event.framePhase))},
        {"attempt", nullable(event.attempt)},
        {"segment", nullable(event.segment)},
        {"pipelineGeneration", nullable(event.pipelineGeneration)},
        {"trackRevision", nullable(event.trackRevision)},
        {"commandId", nullable(event.commandId)},
        {"a", nullableSigned(event.a)},
        {"b", nullableSigned(event.b)},
        {"critical", (event.flags & 1u) != 0}};
}

nlohmann::json sampleJson(const platform::Sample& sample) {
    using namespace platform;
    return nlohmann::json{
        {"monoNs", std::to_string(sample.monoNs)},
        {"intervalMs", sample.intervalMs},
        {"frame", sample.frame},
        {"heartbeatAgeMs", sample.heartbeatAgeMs},
        {"eventsPublished", sample.eventsPublished},
        {"producerDrops", sample.producerDrops},
        {"overwritten", sample.overwritten},
        {"queueHighWater", sample.queueHighWater},
        {"reporterDrainUs", sample.reporterDrainUs},
        {"route", routeName(static_cast<RouteId>(sample.route))},
        {"phase", framePhaseName(static_cast<FramePhase>(sample.phase))},
        {"frameLate", sample.frameLate != 0}};
}

std::vector<const char*> buildFeatures(const platform::BuildInfo& build) {
    std::vector<const char*> features;
    if (build.ffmpeg) features.push_back("ffmpeg");
    if (build.libass) features.push_back("libass");
    return features;
}

std::int64_t steadyNowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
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

platform::Recorder& Server::rec() {
    return recorder_ ? *recorder_ : platform::recorder();
}

std::string Server::eventsJson(bool haveSince, std::uint64_t since, std::size_t limit,
                               const std::string& bootRequest, int* status) {
    using namespace platform;
    Recorder& recorder = rec();
    const std::string boot = recorder.bootId();
    // A cursor from another process is not a cursor: say so instead of serving
    // this boot's events under the previous boot's identity.
    if (!bootRequest.empty() && bootRequest != boot) {
        if (status) *status = 409;
        return nlohmann::json{{"error", "boot_changed"}, {"bootId", boot}}.dump();
    }
    std::uint64_t oldestSeq = 1;
    std::uint64_t latestSeq = 0;
    recorder.eventsRange(&oldestSeq, &latestSeq);
    // No cursor starts at the oldest retained event.
    const std::uint64_t cursor = haveSince ? since : (oldestSeq > 0 ? oldestSeq - 1 : 0);
    std::vector<EventRecord> events(limit);
    const std::size_t count = recorder.eventsSince(cursor, events.data(), events.size());

    nlohmann::json gap = nullptr;
    if (haveSince && count > 0 && cursor + 1 < oldestSeq) {
        // Retention moved on: name the missing range, never hide it.
        gap = nlohmann::json{
            {"reason", "overwritten"}, {"fromSeq", cursor + 1}, {"toSeq", oldestSeq - 1}};
    }
    nlohmann::json list = nlohmann::json::array();
    for (std::size_t i = 0; i < count; ++i) list.push_back(eventJson(recorder, events[i]));
    const std::uint64_t nextSince = count > 0 ? events[count - 1].seq : cursor;
    const RecorderCounters counters = recorder.counters();
    return nlohmann::json{{"schemaVersion", kDiagnosticsSchemaVersion},
                          {"bootId", boot},
                          {"oldestSeq", oldestSeq},
                          {"latestSeq", latestSeq},
                          {"nextSince", nextSince},
                          {"hasMore", count == limit && nextSince < latestSeq},
                          {"gap", std::move(gap)},
                          {"producerDrops", counters.producerDrops},
                          {"events", std::move(list)}}
        .dump();
}

std::string Server::diagnosticsJson(int seconds) {
    using namespace platform;
    Recorder& recorder = rec();
    const BuildInfo build = recorder.build();
    const RecorderCounters counters = recorder.counters();
    const std::int64_t nowNs = steadyNowNs();
    std::uint64_t oldestSeq = 1;
    std::uint64_t latestSeq = 0;
    recorder.eventsRange(&oldestSeq, &latestSeq);

    // Events: the requested window, bounded by the ring and by the response cap.
    std::vector<EventRecord> events(static_cast<std::size_t>(Recorder::kEventCapacity));
    const std::size_t eventCount = recorder.eventsSince(0, events.data(), events.size());
    const std::int64_t windowNs = static_cast<std::int64_t>(seconds) * 1'000'000'000LL;
    nlohmann::json wireEvents = nlohmann::json::array();
    std::size_t serializedBytes = 0;
    bool truncated = false;
    std::int64_t oldestRetainedNs = nowNs;
    for (std::size_t i = 0; i < eventCount; ++i) {
        const EventRecord& event = events[i];
        if (static_cast<std::int64_t>(event.monoNs) < nowNs - windowNs) continue;
        if (serializedBytes >= kMaxDiagnosticsBytes) {
            truncated = true;
            break;
        }
        nlohmann::json json = eventJson(recorder, event);
        serializedBytes += json.dump().size();
        wireEvents.push_back(std::move(json));
        if (static_cast<std::int64_t>(event.monoNs) < oldestRetainedNs)
            oldestRetainedNs = static_cast<std::int64_t>(event.monoNs);
    }

    // Samples come from their own history: an event burst cannot erase them.
    std::vector<Sample> samples(static_cast<std::size_t>(Recorder::kSampleCapacity));
    const std::size_t sampleCount =
        recorder.samplesWithin(windowNs, samples.data(), samples.size());
    nlohmann::json wireSamples = nlohmann::json::array();
    std::int64_t oldestSampleNs = nowNs;
    for (std::size_t i = 0; i < sampleCount; ++i) {
        wireSamples.push_back(sampleJson(samples[i]));
        if (static_cast<std::int64_t>(samples[i].monoNs) < oldestSampleNs)
            oldestSampleNs = static_cast<std::int64_t>(samples[i].monoNs);
    }

    nlohmann::json wireAnchors = nlohmann::json::array();
    std::array<ClockAnchor, Recorder::kClockAnchors> anchors{};
    const std::size_t anchorCount = recorder.clockAnchors(anchors.data(), anchors.size());
    for (std::size_t i = 0; i < anchorCount; ++i)
        wireAnchors.push_back({{"monoNs", std::to_string(anchors[i].monoNs)},
                               {"utcMs", anchors[i].utcMs},
                               {"uncertaintyMs", anchors[i].uncertaintyMs}});

    std::vector<EventRecord> critical(static_cast<std::size_t>(Recorder::kCriticalCapacity));
    const std::size_t criticalCount = recorder.criticalEvents(critical.data(), critical.size());
    nlohmann::json wireCritical = nlohmann::json::array();
    for (std::size_t i = 0; i < criticalCount; ++i)
        wireCritical.push_back(eventJson(recorder, critical[i]));

    // /state rides along, so one request answers "what is on screen and how did
    // it get here"; both halves publish their own observation time.
    nlohmann::json state = nlohmann::json::object();
    try {
        state = nlohmann::json::parse(stateJson());
    } catch (const std::exception&) {
    }

    bool utcKnown = false;
    const std::int64_t utcMs = recorder.utcMsFor(nowNs, &utcKnown);
    nlohmann::json features = nlohmann::json::array();
    for (const char* feature : buildFeatures(build)) features.push_back(feature);

    const std::int64_t eventCoverageMs =
        oldestRetainedNs >= nowNs ? 0 : (nowNs - oldestRetainedNs) / 1'000'000;
    const std::int64_t sampleCoverageMs =
        oldestSampleNs >= nowNs ? 0 : (nowNs - oldestSampleNs) / 1'000'000;
    return nlohmann::json{
        {"schemaVersion", kDiagnosticsSchemaVersion},
        {"bootId", recorder.bootId()},
        {"build",
         {{"version", build.version},
          {"commit", build.commit},
          {"dirty", build.dirty},
          {"mode", build.mode},
          {"features", std::move(features)}}},
        {"capture",
         {{"monoNs", std::to_string(nowNs)},
          {"utcMs", utcKnown ? nlohmann::json(utcMs) : nlohmann::json(nullptr)},
          {"stateAgeMs", 0},
          {"frameHeartbeatAgeMs", recorder.heartbeatAgeMs()},
          {"lastFramePhase", framePhaseName(recorder.lastFramePhase())},
          {"throughSeq", latestSeq},
          {"requestedSeconds", seconds},
          {"eventCoverageMs", eventCoverageMs},
          {"sampleCoverageMs", sampleCoverageMs},
          {"complete", eventCoverageMs >= static_cast<std::int64_t>(seconds) * 1000 &&
                           sampleCoverageMs >= static_cast<std::int64_t>(seconds) * 1000},
          {"truncated", truncated}}},
        {"state", std::move(state)},
        {"events", std::move(wireEvents)},
        {"samples", std::move(wireSamples)},
        // /metrics is a later stage (frame-owned measurement window); an empty
        // object here is the honest "no window requested" answer.
        {"metrics", nlohmann::json::object()},
        {"recorder",
         {{"capacity", Recorder::kEventCapacity},
          {"criticalCapacity", Recorder::kCriticalCapacity},
          {"sampleCapacity", Recorder::kSampleCapacity},
          {"oldestSeq", oldestSeq},
          {"latestSeq", latestSeq},
          {"attempted", counters.attempted},
          {"published", counters.published},
          {"overwritten", counters.overwritten},
          {"producerDrops", counters.producerDrops},
          {"suppressed", counters.suppressed},
          {"criticalEvents", criticalCount},
          {"sampleGaps", counters.sampleGaps},
          {"maxReporterLagMs", counters.maxReporterLagMs},
          {"queueHighWater", counters.queueHighWater},
          {"reporterWakes", counters.reporterWakes},
          {"reporterDrainUs", counters.reporterDrainUs},
          {"detailLevel", levelName(recorder.detailLevel())},
          {"storageBytes", counters.storageBytes},
          // The ruling asks for the target's real answer, not an assumption.
          {"lockFree64", std::atomic<std::uint64_t>::is_always_lock_free}}},
        {"clockAnchors", std::move(wireAnchors)},
        // Reserved critical history: what an error burst must not erase.
        {"critical", std::move(wireCritical)},
        {"incidents", nlohmann::json::array()}}
        .dump();
}

bool Server::start(const Config& cfg) {
    if (running_.load()) return false;
    if (!cfg.enabled || cfg.token.empty()) {
        std::fprintf(stderr, "silo-debug: not started (enabled=%d tokenSet=%d)\n",
                     (int)cfg.enabled, (int)!cfg.token.empty());
        SILO_EVENT_FROM(platform::ProducerSlot::Http, platform::EventCode::DebugApiDisabled,
                        {.level = platform::Level::Warn,
                         .a = cfg.enabled ? 1 : 0,
                         .b = cfg.token.empty() ? 0 : 1});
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

    svr.Get("/diagnostics", [this](const httplib::Request& req, httplib::Response& res) {
        InflightGuard guard(this);
        int seconds = kDefaultDiagnosticsSeconds;
        if (req.has_param("seconds")) {
            std::uint64_t raw = 0;
            if (!parseCommandId(req.get_param_value("seconds"), raw) || raw == 0) {
                res.status = 400;
                res.set_content("{\"error\":\"bad seconds\"}", "application/json");
                return;
            }
            seconds = static_cast<int>(std::min<std::uint64_t>(raw, kMaxDiagnosticsSeconds));
        }
        res.set_header("Cache-Control", "no-store");
        res.set_content(diagnosticsJson(seconds), "application/json");
    });

    svr.Get("/frame-budget", [this](const httplib::Request& req, httplib::Response& res) {
        InflightGuard guard(this);
        res.set_header("Cache-Control", "no-store");
        const std::string run = req.has_param("run") ? req.get_param_value("run") : std::string();
        if (run.empty()) {
            res.status = 400;
            res.set_content("{\"error\":\"missing run\"}", "application/json");
            return;
        }
        int seconds = kDefaultDiagnosticsSeconds;
        if (req.has_param("seconds")) {
            std::uint64_t raw = 0;
            if (!parseCommandId(req.get_param_value("seconds"), raw) || raw == 0) {
                res.status = 400;
                res.set_content("{\"error\":\"bad seconds\"}", "application/json");
                return;
            }
            seconds = static_cast<int>(std::min<std::uint64_t>(raw, kMaxDiagnosticsSeconds));
        }
        // Copy the immutable snapshot the frame thread published, then format on
        // this HTTP worker: the handler never traverses live frame state.
        auto snapshot = std::make_unique<platform::FrameBudgetSnapshot>();
        if (!platform::lookupFrameBudget(run.c_str(), *snapshot)) {
            res.status = 404;
            res.set_content("{\"error\":\"unknown_run\"}", "application/json");
            return;
        }
        res.set_content(platform::frameBudgetJson(*snapshot, seconds), "application/json");
    });

    svr.Get("/events", [this](const httplib::Request& req, httplib::Response& res) {
        InflightGuard guard(this);
        bool haveSince = false;
        std::uint64_t since = 0;
        if (req.has_param("since")) {
            if (!parseCommandId(req.get_param_value("since"), since)) {
                res.status = 400;
                res.set_content("{\"error\":\"bad since\"}", "application/json");
                return;
            }
            haveSince = true;
        }
        std::uint64_t limit = kDefaultEventLimit;
        if (req.has_param("limit")) {
            std::uint64_t raw = 0;
            if (!parseCommandId(req.get_param_value("limit"), raw)) {
                res.status = 400;
                res.set_content("{\"error\":\"bad limit\"}", "application/json");
                return;
            }
            limit = std::clamp<std::uint64_t>(raw == 0 ? kDefaultEventLimit : raw, 1,
                                              kMaxEventLimit);
        }
        int status = 200;
        std::string body = eventsJson(haveSince, since, static_cast<std::size_t>(limit),
                                      req.get_param_value("bootId"), &status);
        res.status = status;
        res.set_header("Cache-Control", "no-store");
        res.set_content(body, "application/json");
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

    svr.Post("/text", [this](const httplib::Request& req, httplib::Response& res) {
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
        for (auto it = body.begin(); it != body.end(); ++it)
            if (it.key() != "text" && it.key() != "done") return reject("unknown field");
        if (!body.contains("text") || !body["text"].is_string()) return reject("text required");
        bool done = false;
        if (body.contains("done")) {
            if (!body["done"].is_boolean()) return reject("done must be boolean");
            done = body["done"].get<bool>();
        }
        const std::string text = body["text"].get<std::string>();
        if (text.size() > kMaxTextBytes) return reject("text too long");
        if (!textHandler_) {
            res.status = 503;
            res.set_content("{\"error\":\"text input not admitted\"}", "application/json");
            return;
        }
        const CommandAck ack = textHandler_(text, done);
        if (!ack.accepted || ack.id == 0) {
            res.status = 503;
            res.set_content(nlohmann::json{{"error", safeError(ack.error, "text not accepted")}}
                                .dump(),
                            "application/json");
            return;
        }
        recordAdmission(ack.id);
        logLine("text: queued (" + std::to_string(text.size()) + " bytes" +
                (done ? ", done" : "") + ")");
        res.status = 202;
        res.set_content(nlohmann::json{{"queued", true},
                                       {"id", ack.id},
                                       {"textLength", text.size()},
                                       {"done", done}}
                            .dump(),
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

    svr.Post("/open", [this](const httplib::Request& req, httplib::Response& res) {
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
        for (auto it = body.begin(); it != body.end(); ++it)
            if (it.key() != "url") return reject("unknown field");
        if (!body.contains("url") || !body["url"].is_string()) return reject("url required");
        const std::string uri = body["url"].get<std::string>();
        if (uri.empty()) return reject("missing url");
        if (!openHandler_) {
            res.status = 503;
            res.set_content("{\"error\":\"open not accepted\"}", "application/json");
            return;
        }
        const CommandAck ack = openHandler_(uri);
        if (!ack.accepted || ack.id == 0) {
            // A link that is not saved (or not available) is refused here, not
            // opened on a guess: the caller saves it as a source first.
            res.status = 409;
            res.set_content(nlohmann::json{{"error", safeError(ack.error, "not opened")}}.dump(),
                            "application/json");
            return;
        }
        recordAdmission(ack.id);
        logLine("open: queued");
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
        out["durable"] = haveResult ? commandDurable(state) : nlohmann::json(nullptr);
        // Provider errors can quote a rejected URI; redact before answering.
        out["error"] = media::redactText(haveResult ? resultError(result) : std::string());
        res.set_content(out.dump(), "application/json");
    });

    // 127.0.0.1 unless lan && tokenSet (bindAny).
    const char* host = cfg.bindAny() ? "0.0.0.0" : "127.0.0.1";
    int port = cfg.port == 0 ? svr.bind_to_any_port(host) : (svr.bind_to_port(host, cfg.port) ? cfg.port : -1);
    if (port < 0) {
        std::fprintf(stderr, "silo-debug: cannot bind %s:%u\n", host, cfg.port);
        SILO_EVENT_FROM(platform::ProducerSlot::Http, platform::EventCode::DebugApiBindFailed,
                        {.level = platform::Level::Warn, .a = cfg.port});
        impl_.reset();
        return false;
    }
    boundPort_ = (uint16_t)port;
    stopRequested_ = false;
    stopFinalized_ = false;
    shotStopping_ = false;
    running_ = true;
    threadDone_ = false;
    thread_ = std::thread([this] {
        impl_->svr.listen_after_bind();
        threadDone_ = true;
    });
    logLine("debugapi listening port " + std::to_string(boundPort_) + (cfg.bindAny() ? " (LAN)" : " (loopback)"));
    std::fprintf(stderr, "silo-debug: listening on port %u (%s)\n", boundPort_, cfg.bindAny() ? "LAN" : "loopback");
    SILO_EVENT_FROM(platform::ProducerSlot::Http, platform::EventCode::DebugApiListening,
                    {.a = boundPort_, .b = cfg.bindAny() ? 1 : 0});
    return true;
}

void Server::requestStop() {
    std::lock_guard<std::mutex> life(stopMutex_);
    if (stopRequested_) return;
    stopRequested_ = true;
    if (!running_.load() && !impl_) {
        // Never started (disabled/failed bind): no listener or handler to drain.
        stopFinalized_ = true;
        return;
    }
    running_.store(false);
    // Resolve/cancel a pending /screenshot capture before any join: its HTTP
    // handler waits on shotCv_ for up to 2 s and must wake promptly.
    {
        std::lock_guard<std::mutex> lk(shotMutex_);
        shotStopping_ = true;
        shotPending_ = false;
        shotReady_ = false;
        ++shotGen_;
    }
    shotCv_.notify_all();
    if (impl_) impl_->svr.stop();
}

bool Server::stopSettled() const {
    if (!stopRequested_.load() || running_.load() || !threadDone_.load()) return false;
    std::lock_guard<std::mutex> lk(inflightMutex_);
    return inflight_ == 0;
}

bool Server::pollStop() {
    std::lock_guard<std::mutex> life(stopMutex_);
    if (!stopRequested_ || running_.load() || !threadDone_.load()) return false;
    {
        std::lock_guard<std::mutex> lk(inflightMutex_);
        if (inflight_ != 0) return false;
    }
    if (thread_.joinable()) thread_.join();
    impl_.reset();
    if (!stopFinalized_) {
        stopFinalized_ = true;
        logLine("debugapi stopped");
        SILO_EVENT_FROM(platform::ProducerSlot::Http, platform::EventCode::DebugApiStopped);
    }
    return true;
}

bool Server::stopWithin(std::chrono::milliseconds budget) {
    requestStop();
    const auto deadline = std::chrono::steady_clock::now() + budget;
    while (!pollStop()) {
        if (std::chrono::steady_clock::now() >= deadline) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

void Server::stop() {
    {
        std::lock_guard<std::mutex> life(stopMutex_);
        if (!running_.load() && !stopRequested_.load() && !impl_) return;
        if (stopFinalized_ && !running_.load() && !impl_) return;
    }
    requestStop();
    // Legacy unbounded drain (tests and non-platform callers). Production close
    // uses requestStop()/pollStop() inside PlatformClose's bounded stage.
    while (!pollStop()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
}

void Server::serviceScreenshot() {
    if (stopRequested_.load()) return;
    uint64_t gen = 0;
    {
        std::lock_guard<std::mutex> lk(shotMutex_);
        if (shotStopping_ || !shotPending_ || shotReady_) return;
        gen = shotPendingGen_;
    }
    if (!screenshotProvider_) return;
    std::string png;
    bool ok = screenshotProvider_(png); // frame thread: EGL-affine capture
    {
        std::lock_guard<std::mutex> lk(shotMutex_);
        if (shotStopping_ || !shotPending_ || shotPendingGen_ != gen)
            return; // superseded/timed out/cancelled: discard
        shotPng_ = std::move(png);
        shotOk_ = ok;
        shotReadyGen_ = gen;
        shotReady_ = true;
    }
    shotCv_.notify_all();
}

bool Server::captureViaFrameThread(std::string& pngOut) {
    if (!screenshotProvider_ || stopRequested_.load()) return false;
    uint64_t gen = 0;
    {
        std::lock_guard<std::mutex> lk(shotMutex_);
        if (shotStopping_) return false;
        gen = ++shotGen_;
        shotPendingGen_ = gen;
        shotPending_ = true;
        shotReady_ = false;
        shotOk_ = false;
        shotPng_.clear();
    }
    std::unique_lock<std::mutex> lk(shotMutex_);
    bool ready = shotCv_.wait_for(lk, kShotDeadline, [&] {
        return (shotReady_ && shotReadyGen_ == gen) || shotStopping_ || stopRequested_.load();
    });
    if (!ready || shotStopping_ || stopRequested_.load()) {
        if (shotPendingGen_ == gen) shotPending_ = false;
        if (shotReadyGen_ == gen) {
            shotReady_ = false;
            shotOk_ = false;
            shotPng_.clear();
        }
        return false;
    }
    bool ok = shotOk_ && shotReadyGen_ == gen;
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
    auto snapshot = std::make_shared<const State>(std::move(state));
    std::lock_guard<std::mutex> lock(stateMutex_);
    published_ = std::move(snapshot);
}

std::string Server::stateJson() {
    // Copy only an immutable shared snapshot (cheap, brief lock); every parse,
    // copy of elements and serialization happens on this HTTP reader without
    // holding the publication mutex, so a slow reader never blocks publish.
    std::shared_ptr<const State> snapshot;
    if (stateProvider_) {
        snapshot = std::make_shared<const State>(stateProvider_());
    } else {
        std::lock_guard<std::mutex> lock(stateMutex_);
        snapshot = published_;
    }
    static const State kEmptyState;
    const State& s = snapshot ? *snapshot : kEmptyState;
    if (stateSerializeObserver_) stateSerializeObserver_();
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
    // Typed frame-thread facts are merged on the reader, never by reparsing and
    // redumping the player JSON every frame.
    if (s.remote.present) {
        json recent = json::array();
        for (int code : s.remote.recentCodes) recent.push_back(code);
        player["remote"] = {{"rawEvents", s.remote.rawEvents},
                            {"semanticEvents", s.remote.semanticEvents},
                            {"keyboardEnters", s.remote.keyboardEnters},
                            {"keyboardLeaves", s.remote.keyboardLeaves},
                            {"keyboardOtherSurface", s.remote.keyboardOtherSurface},
                            {"seats", s.remote.seats},
                            {"keyboards", s.remote.keyboards},
                            {"lastKeySeat", s.remote.lastKeySeat},
                            {"keyMask", s.remote.keyMask},
                            {"keyboardPresent", s.remote.keyboardPresent},
                            {"recentCodes", std::move(recent)}};
    }
    if (!s.qaRefusal.empty()) player["qaRefusal"] = s.qaRefusal;
    // frameBudget is the immutable snapshot the frame thread published, never a
    // traversal of live frame state from this HTTP worker. No snapshot yet =
    // null, not a zero-filled measurement.
    {
        auto snapshot = std::make_unique<platform::FrameBudgetSnapshot>();
        if (platform::latestFrameBudget(*snapshot)) {
            try {
                player["frameBudget"] = json::parse(platform::frameBudgetPlayerJson(*snapshot));
            } catch (const std::exception&) {
                player["frameBudget"] = nullptr;
            }
        } else {
            player["frameBudget"] = nullptr;
        }
    }
    json lines = json::array();
    for (const std::string& l : s.log) lines.push_back(l);
    {
        std::vector<std::string> serverLog;
        {
            std::lock_guard<std::mutex> lk(logMutex_);
            serverLog.assign(log_.begin(), log_.end());
        }
        for (const std::string& l : serverLog) lines.push_back(l);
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
    json railIds = json::array();
    for (const std::string& rail : s.rails) railIds.push_back(rail);
    json out = {{"route", s.route},
                {"focusedElement", s.focusedElement},
                {"rails", railIds},
                {"elements", elements},
                {"player", player},
                {"log", lines},
                {"resume",
                 {{"identityKnown", s.resume.identityKnown},
                  {"identityStrength", s.resume.identityStrength},
                  {"offeredPositionNs", s.resume.offeredPositionNs
                                            ? json(*s.resume.offeredPositionNs)
                                            : json(nullptr)},
                  {"decision", s.resume.decision ? json(*s.resume.decision) : json(nullptr)},
                  {"watched", s.resume.watched}}},
                {"ui",
                 {{"chapter", std::move(chapter)},
                  {"hud", {{"visible", s.ui.hudVisible}, {"menu", s.ui.hudMenu}}},
                  {"topLayer", s.ui.topLayer},
                  {"topLayerFocus", s.ui.topLayerFocus}}},
                {"font",
                 {{"backend", s.font.backend},
                  {"fallbackReason", s.font.fallbackReason ? json(*s.font.fallbackReason)
                                                           : json(nullptr)}}},
                // The last committed source mutation with its durability bit.
                {"sources",
                 {{"outcome", s.sources.outcome},
                  {"durable", s.sources.durable},
                  {"count", s.sources.count},
                  {"selectedIndex", s.sources.selectedIndex},
                  {"error", media::redactText(s.sources.error)}}},
                // Where durable state lives, and why not when it does not.
                {"stateStore",
                 {{"durable", s.stateStore.durable},
                  {"reason", media::redactText(s.stateStore.reason)},
                  {"candidates", s.stateStore.candidates}}},
                // Backward-compatible Task 5 fields.
                {"state", s.state},
                {"width", s.width},
                {"height", s.height},
                {"frames", s.frames},
                {"presentErrors", s.presentErrors}};
    return out.dump();
}

} // namespace debugapi
