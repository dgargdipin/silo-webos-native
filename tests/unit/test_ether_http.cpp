#include <doctest.h>

#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <httplib/httplib.h>

#include "ether/contract.hpp"
#include "ether/http_client.hpp"

// Loopback Ether surface for the HTTP layer (packet ET): status families,
// bounded body, deadlines, cancellation, redirect cap and credential-safe
// failure text. No JSON is parsed here; the body is handed to
// ether/contract.hpp, which the last case proves still works.
#ifdef SILO_HAVE_LIBCURL

using namespace std::chrono_literals;

namespace {

constexpr const char* kToken = "tok-ether-9f3a";
constexpr const char* kProblemUnauthorized =
    R"({"type":"https://siloserver.org/docs/api/v2/problems/unauthorized","title":"Unauthorized","status":401,"detail":"The credential was not accepted.","instance":"urn:silo:request:test"})";

struct Loopback {
    Loopback() { srv.set_logger([](const httplib::Request&, const httplib::Response&) {}); }
    ~Loopback() {
        srv.stop();
        if (thread.joinable()) thread.join();
    }
    bool start() {
        port = srv.bind_to_any_port("127.0.0.1");
        if (port <= 0) return false;
        thread = std::thread([this] { srv.listen_after_bind(); });
        srv.wait_until_ready();
        return true;
    }
    std::string url(const std::string& path) const {
        return "http://127.0.0.1:" + std::to_string(port) + path;
    }
    httplib::Server srv;
    std::thread thread;
    int port = -1;
};

} // namespace

TEST_CASE("ether-http: a 200 JSON body is returned intact for contract parsing") {
    Loopback server;
    server.srv.Get("/api/v2/home/capabilities", [](const httplib::Request&, httplib::Response& res) {
        res.set_content(R"({"state":"available","allowed":true})", "application/json");
    });
    REQUIRE(server.start());

    ether::HttpResponse res = ether::perform({.method = "GET", .url = server.url("/api/v2/home/capabilities")});
    CHECK(res.ok());
    CHECK(res.error == ether::HttpError::Ok);
    CHECK(res.status == 200);
    CHECK(res.problem == ether::ProblemFamily::None);
    CHECK(res.detail.empty());
    CHECK(res.contentType.rfind("application/json", 0) == 0);
    CHECK(res.body == R"({"state":"available","allowed":true})");
}

TEST_CASE("ether-http: every contract status family is classified from the status line") {
    Loopback server;
    server.srv.Get(R"(/api/v2/status/(\d+))", [](const httplib::Request& req, httplib::Response& res) {
        res.status = std::stoi(req.matches[1]);
        if (res.status != 204) res.set_content(R"({"status":"refused"})", "application/json");
    });
    REQUIRE(server.start());

    const struct {
        long status;
        ether::ProblemFamily family;
    } cases[] = {
        {400, ether::ProblemFamily::BadRequest},   {401, ether::ProblemFamily::Unauthorized},
        {403, ether::ProblemFamily::Forbidden},    {404, ether::ProblemFamily::NotFound},
        {409, ether::ProblemFamily::Conflict},     {422, ether::ProblemFamily::Unplayable},
        {429, ether::ProblemFamily::RateLimited},  {500, ether::ProblemFamily::ServerError},
        {503, ether::ProblemFamily::Unavailable},  {418, ether::ProblemFamily::Unexpected},
    };
    for (const auto& c : cases) {
        CAPTURE(c.status);
        ether::HttpResponse res =
            ether::perform({.method = "GET", .url = server.url("/api/v2/status/" + std::to_string(c.status))});
        CHECK(res.error == ether::HttpError::Status);
        CHECK(res.status == c.status);
        CHECK(res.problem == c.family);
        CHECK(res.detail.find(std::to_string(c.status)) != std::string::npos);
        CHECK(res.body == R"({"status":"refused"})"); // the caller decides, the transport does not
    }

    ether::HttpResponse noContent = ether::perform({.method = "GET", .url = server.url("/api/v2/status/204")});
    CHECK(noContent.ok());
    CHECK(noContent.body.empty());
}

TEST_CASE("ether-http: a plain-text refusal stays distinguishable by content type") {
    Loopback server;
    server.srv.Get("/api/v2/playback/start", [](const httplib::Request&, httplib::Response& res) {
        res.status = 422;
        res.set_content("Playback unavailable\n", "text/plain");
    });
    REQUIRE(server.start());

    ether::HttpResponse res = ether::perform({.method = "GET", .url = server.url("/api/v2/playback/start")});
    CHECK(res.error == ether::HttpError::Status);
    CHECK(res.problem == ether::ProblemFamily::Unplayable);
    CHECK(res.contentType.rfind("text/plain", 0) == 0);
}

TEST_CASE("ether-http: a stalled response hits the explicit deadline") {
    auto release = std::make_shared<std::atomic<bool>>(false);
    Loopback server;
    server.srv.Get("/api/v2/home/sections", [release](const httplib::Request&, httplib::Response&) {
        while (!release->load()) std::this_thread::sleep_for(20ms);
    });
    REQUIRE(server.start());

    ether::HttpLimits limits;
    limits.connectTimeoutSeconds = 1;
    limits.timeoutSeconds = 1;
    const auto started = std::chrono::steady_clock::now();
    ether::HttpResponse res = ether::perform({.method = "GET", .url = server.url("/api/v2/home/sections")}, limits);
    const auto elapsed = std::chrono::steady_clock::now() - started;
    release->store(true);
    CHECK(res.error == ether::HttpError::Timeout);
    CHECK(elapsed < 4s);
}

TEST_CASE("ether-http: an oversized body is refused, never truncated into a document") {
    Loopback server;
    server.srv.Get("/api/v2/home/sections", [](const httplib::Request&, httplib::Response& res) {
        res.set_content(std::string(8 * 1024, 'x'), "application/json");
    });
    REQUIRE(server.start());

    ether::HttpLimits limits;
    limits.maxResponseBytes = 512;
    ether::HttpResponse res = ether::perform({.method = "GET", .url = server.url("/api/v2/home/sections")}, limits);
    CHECK(res.error == ether::HttpError::TooLarge);
    CHECK(res.body.empty());
    CHECK(res.detail.find("512") != std::string::npos);
}

TEST_CASE("ether-http: cancellation from another thread returns promptly") {
    auto hits = std::make_shared<std::atomic<int>>(0);
    auto release = std::make_shared<std::atomic<bool>>(false);
    Loopback server;
    server.srv.Get("/api/v2/home/sections", [hits, release](const httplib::Request&, httplib::Response&) {
        hits->fetch_add(1);
        while (!release->load()) std::this_thread::sleep_for(20ms);
    });
    REQUIRE(server.start());

    std::stop_source stop;
    ether::HttpResponse res;
    const auto started = std::chrono::steady_clock::now();
    std::thread caller([&] {
        res = ether::perform({.method = "GET", .url = server.url("/api/v2/home/sections")}, {}, stop.get_token());
    });
    while (hits->load() == 0) std::this_thread::sleep_for(10ms);
    stop.request_stop();
    caller.join();
    const auto elapsed = std::chrono::steady_clock::now() - started;
    release->store(true);
    CHECK(res.error == ether::HttpError::Cancelled);
    CHECK(elapsed < 3s);

    // An already-cancelled attempt never reaches the server.
    const int before = hits->load();
    ether::HttpResponse refused = ether::perform({.method = "GET", .url = server.url("/api/v2/home/sections")}, {},
                                                 stop.get_token());
    CHECK(refused.error == ether::HttpError::Cancelled);
    CHECK(hits->load() == before);
}

TEST_CASE("ether-http: the redirect cap refuses a loop instead of following it forever") {
    Loopback server;
    server.srv.Get("/api/v2/loop", [](const httplib::Request&, httplib::Response& res) {
        res.set_redirect("/api/v2/loop");
    });
    REQUIRE(server.start());

    ether::HttpLimits limits;
    limits.maxRedirects = 3;
    ether::HttpResponse res = ether::perform({.method = "GET", .url = server.url("/api/v2/loop")}, limits);
    CHECK(res.error == ether::HttpError::TooManyRedirects);
}

TEST_CASE("ether-http: only the documented headers go out, and the token is in no error text") {
    struct Seen {
        std::mutex mutex;
        std::string authorization;
        std::string client;
        std::string deviceId;
        std::string clientVersion;
        std::string devicePlatform;
        std::string profileId;
        std::string acceptLanguage;
    };
    auto seen = std::make_shared<Seen>();
    Loopback server;
    server.srv.Get("/api/v2/playback/capabilities", [seen](const httplib::Request& req, httplib::Response& res) {
        std::lock_guard<std::mutex> lk(seen->mutex);
        seen->authorization = req.get_header_value("Authorization");
        seen->client = req.get_header_value("X-Silo-Client");
        seen->deviceId = req.get_header_value("X-Silo-Device-Id");
        seen->clientVersion = req.get_header_value("X-Silo-Client-Version");
        seen->devicePlatform = req.get_header_value("X-Silo-Device-Platform");
        seen->profileId = req.get_header_value("X-Profile-Id");
        seen->acceptLanguage = req.get_header_value("Accept-Language");
        res.status = 401;
        res.set_content(kProblemUnauthorized, "application/problem+json");
    });
    REQUIRE(server.start());

    ether::HttpRequest request;
    request.url = server.url("/api/v2/playback/capabilities");
    request.identity.bearerToken = kToken;
    request.identity.client = "silo-webos-native";
    request.identity.deviceId = "device-1";
    request.identity.clientVersion = "0.4.0";
    request.identity.devicePlatform = "webos";
    request.identity.profileId = "profile-7";
    request.identity.acceptLanguage = "en-US";
    const ether::HttpResponse res = ether::perform(request);

    {
        std::lock_guard<std::mutex> lk(seen->mutex);
        CHECK(seen->authorization == std::string("Bearer ") + kToken);
        CHECK(seen->client == "silo-webos-native");
        CHECK(seen->deviceId == "device-1");
        CHECK(seen->clientVersion == "0.4.0");
        CHECK(seen->devicePlatform == "webos");
        CHECK(seen->profileId == "profile-7");
        CHECK(seen->acceptLanguage == "en-US");
    }

    CHECK(res.error == ether::HttpError::Status);
    CHECK(res.problem == ether::ProblemFamily::Unauthorized);
    CHECK(res.contentType.rfind("application/problem+json", 0) == 0);
    // The body is the server's document (safe to parse); the token is not in it
    // and no failure text was built from the request.
    const std::string logLine = std::string("ether-http ") + ether::httpErrorName(res.error) + " " +
                                ether::problemFamilyName(res.problem) + ": " + res.detail;
    CHECK(logLine.find(kToken) == std::string::npos);
    CHECK(res.body.find(kToken) == std::string::npos);

    // Parsing is the contract layer's job and the body is still a whole problem.
    const ether::Parsed<ether::ApiProblem> problem = ether::parseApiProblem(res.body);
    REQUIRE(problem.ok());
    CHECK(problem.value.status == 401);
    CHECK(problem.value.type.find("unauthorized") != std::string::npos);
}

TEST_CASE("ether-http: URL and redirect policy refuses unsafe or malformed targets") {
    ether::ParsedHttpUrl from;
    std::string error;
    REQUIRE(ether::parseHttpUrl("http://example.test:80/a", from, error));
    CHECK(from.scheme == "http");
    CHECK(from.host == "example.test");
    CHECK(from.port == 80);
    CHECK(error.empty());

    ether::ParsedHttpUrl httpsDefault;
    REQUIRE(ether::parseHttpUrl("https://example.test/path", httpsDefault, error));
    CHECK(httpsDefault.port == 443);

    for (const char* bad : {"", "not a url", "example.test/x", "ftp://example.test/x",
                            "file:///etc/passwd", "https://user:pass@example.test/x",
                            "https:///missing-host", "http://host:port/x",
                            "http://host:70000/x", "https://host/a b"}) {
        CAPTURE(bad);
        ether::ParsedHttpUrl parsed;
        std::string why;
        CHECK_FALSE(ether::parseHttpUrl(bad, parsed, why));
        CHECK_FALSE(why.empty());
    }

    // HTTP -> HTTPS upgrade to the same host is the one allowed scheme hop.
    ether::ParsedHttpUrl upgraded;
    REQUIRE(ether::parseHttpUrl("https://example.test/b", upgraded, error));
    CHECK(ether::redirectTargetAllowed(from, upgraded, error));
    CHECK(error.empty());

    // HTTPS never downgrades to HTTP.
    ether::ParsedHttpUrl httpTarget;
    REQUIRE(ether::parseHttpUrl("http://example.test/b", httpTarget, error));
    CHECK_FALSE(ether::redirectTargetAllowed(httpsDefault, httpTarget, error));
    CHECK(error.find("downgrade") != std::string::npos);

    // Cross-origin host or port is never trusted.
    ether::ParsedHttpUrl otherHost;
    REQUIRE(ether::parseHttpUrl("https://other.test/b", otherHost, error));
    CHECK_FALSE(ether::redirectTargetAllowed(httpsDefault, otherHost, error));
    CHECK(error.find("cross-origin") != std::string::npos);
    ether::ParsedHttpUrl otherPort;
    REQUIRE(ether::parseHttpUrl("https://example.test:8443/b", otherPort, error));
    CHECK_FALSE(ether::redirectTargetAllowed(httpsDefault, otherPort, error));
    ether::ParsedHttpUrl sameOrigin;
    REQUIRE(ether::parseHttpUrl("https://example.test/other", sameOrigin, error));
    CHECK(ether::redirectTargetAllowed(httpsDefault, sameOrigin, error));
    ether::ParsedHttpUrl httpOtherPort;
    REQUIRE(ether::parseHttpUrl("http://example.test:8080/b", httpOtherPort, error));
    CHECK_FALSE(ether::redirectTargetAllowed(from, httpOtherPort, error));
}

TEST_CASE("ether-http: malformed request URLs are refused before any transfer") {
    for (const char* bad : {"ftp://127.0.0.1/x", "http://user:pass@127.0.0.1/x",
                            "https:///missing", "not-a-url"}) {
        CAPTURE(bad);
        ether::HttpResponse res =
            ether::perform({.method = "GET", .url = bad});
        CHECK(res.error == ether::HttpError::InvalidUrl);
        CHECK_FALSE(res.detail.empty());
        CHECK(res.status == 0);
    }
}

TEST_CASE("ether-http: same-origin redirect is followed with credentials intact") {
    struct Seen {
        std::mutex mutex;
        std::string authorization;
        std::string trace;
    };
    auto seen = std::make_shared<Seen>();
    Loopback server;
    server.srv.Get("/api/v2/start", [](const httplib::Request&, httplib::Response& res) {
        res.status = 302;
        res.set_header("Location", "/api/v2/final");
    });
    server.srv.Get("/api/v2/final", [seen](const httplib::Request& req, httplib::Response& res) {
        std::lock_guard<std::mutex> lock(seen->mutex);
        seen->authorization = req.get_header_value("Authorization");
        seen->trace = req.get_header_value("X-Trace");
        res.set_content(R"({"ok":true})", "application/json");
    });
    REQUIRE(server.start());

    ether::HttpRequest request;
    request.url = server.url("/api/v2/start");
    request.identity.bearerToken = kToken;
    request.extraHeaders["X-Trace"] = "trace-1";
    const ether::HttpResponse res = ether::perform(request);
    CHECK(res.ok());
    CHECK(res.status == 200);
    CHECK(res.body == R"({"ok":true})");
    {
        std::lock_guard<std::mutex> lock(seen->mutex);
        CHECK(seen->authorization == std::string("Bearer ") + kToken);
        CHECK(seen->trace == "trace-1");
    }
}

TEST_CASE("ether-http: cross-origin redirect is refused and never receives credentials") {
    struct SeenB {
        std::mutex mutex;
        int hits = 0;
        std::string authorization;
    };
    auto seen = std::make_shared<SeenB>();
    Loopback a;
    Loopback b;
    REQUIRE(b.start());
    b.srv.Get("/target", [seen](const httplib::Request& req, httplib::Response& res) {
        std::lock_guard<std::mutex> lock(seen->mutex);
        ++seen->hits;
        seen->authorization = req.get_header_value("Authorization");
        res.set_content("{}", "application/json");
    });
    a.srv.Get("/start", [&b](const httplib::Request&, httplib::Response& res) {
        res.status = 302;
        res.set_header("Location", b.url("/target"));
    });
    REQUIRE(a.start());

    ether::HttpRequest request;
    request.url = a.url("/start");
    request.identity.bearerToken = kToken;
    request.extraHeaders["X-Trace"] = "secret-trace";
    const ether::HttpResponse res = ether::perform(request);
    CHECK(res.error == ether::HttpError::UnsafeRedirect);
    CHECK(res.detail.find("cross-origin") != std::string::npos);
    {
        std::lock_guard<std::mutex> lock(seen->mutex);
        CHECK(seen->hits == 0);
        CHECK(seen->authorization.empty());
    }
}

TEST_CASE("ether-http: malformed or unsafe redirect Location is refused") {
    Loopback server;
    server.srv.Get("/userinfo", [](const httplib::Request&, httplib::Response& res) {
        res.status = 302;
        res.set_header("Location", "https://alice:secret@example.test/x");
    });
    server.srv.Get("/scheme", [](const httplib::Request&, httplib::Response& res) {
        res.status = 302;
        res.set_header("Location", "ftp://example.test/x");
    });
    REQUIRE(server.start());

    for (const char* path : {"/userinfo", "/scheme"}) {
        CAPTURE(path);
        ether::HttpResponse res = ether::perform({.method = "GET", .url = server.url(path)});
        CHECK(res.error == ether::HttpError::UnsafeRedirect);
        CHECK_FALSE(res.detail.empty());
    }
}

#endif // SILO_HAVE_LIBCURL
