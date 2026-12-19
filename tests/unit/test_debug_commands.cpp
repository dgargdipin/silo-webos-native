#include <doctest.h>

#include <chrono>
#include <map>
#include <mutex>
#include <string>

#include <httplib/httplib.h>
#include <nlohmann/json.hpp>

#include "platform/debug_server.hpp"
#include "ui/text_entry.hpp"

// Real loopback HTTP against debugapi::Server: admission responses, strict
// request validation, live command polling and credential-safe errors.

using nlohmann::json;
using namespace std::chrono_literals;

namespace {

constexpr const char* kToken = "tok-8c1e6";

debugapi::Config testConfig() {
    debugapi::Config cfg;
    cfg.enabled = true;
    cfg.token = kToken;
    cfg.port = 0; // ephemeral
    return cfg;
}

void addAuth(httplib::Client& cli) {
    cli.set_default_headers({{"Authorization", std::string("Bearer ") + kToken}});
}

} // namespace

TEST_CASE("debug commands: /input admission carries a queued id, never execution") {
    debugapi::Config cfg = testConfig();
    std::mutex mutex;
    int calls = 0;
    bool accept = true;
    std::string refusal;
    debugapi::Server srv;
    srv.setKeySubmitHandler([&](ui::RemoteKey) {
        std::lock_guard<std::mutex> lk(mutex);
        ++calls;
        debugapi::Server::CommandAck ack;
        ack.accepted = accept;
        ack.id = accept ? 71 : 0;
        ack.error = accept ? std::string() : refusal;
        return ack;
    });
    REQUIRE(srv.start(cfg));
    httplib::Client cli("127.0.0.1", srv.port());
    addAuth(cli);

    auto res = cli.Post("/input", R"({"key":"enter"})", "application/json");
    REQUIRE(res);
    CHECK(res->status == 200);
    const json admitted = json::parse(res->body);
    CHECK(admitted.value("queued", false));
    CHECK(admitted.value("id", 0) == 71);
    CHECK(admitted.value("key", "") == "enter");
    // An admission is not an execution claim.
    CHECK_FALSE(admitted.contains("ok"));
    CHECK_FALSE(admitted.contains("executed"));
    { std::lock_guard<std::mutex> lk(mutex); CHECK(calls == 1); }

    // Refusal keeps the handler's reason and reports 503, never a fake id.
    {
        std::lock_guard<std::mutex> lk(mutex);
        accept = false;
        refusal = "command queue full";
    }
    res = cli.Post("/input", R"({"key":"right"})", "application/json");
    REQUIRE(res);
    CHECK(res->status == 503);
    CHECK(json::parse(res->body).value("error", "") == "command queue full");

    // Unknown key, malformed JSON, non-object body, non-string key.
    res = cli.Post("/input", R"({"key":"explode"})", "application/json");
    REQUIRE(res);
    CHECK(res->status == 400);
    res = cli.Post("/input", "not-json", "application/json");
    REQUIRE(res);
    CHECK(res->status == 400);
    res = cli.Post("/input", "[]", "application/json");
    REQUIRE(res);
    CHECK(res->status == 400);
    res = cli.Post("/input", R"({"key":5})", "application/json");
    REQUIRE(res);
    CHECK(res->status == 400);
    { std::lock_guard<std::mutex> lk(mutex); CHECK(calls == 2); } // refusals never reached the handler
    srv.stop();
}

TEST_CASE("debug commands: /input without an admission handler is refused, never legacy-ok") {
    debugapi::Config cfg = testConfig();
    debugapi::Server srv;
    REQUIRE(srv.start(cfg));
    httplib::Client cli("127.0.0.1", srv.port());
    addAuth(cli);

    // There used to be a second, boolean registration whose response was
    // {"ok":true}. It is gone: no handler means 503 with a reason.
    auto res = cli.Post("/input", R"({"key":"enter"})", "application/json");
    REQUIRE(res);
    CHECK(res->status == 503);
    const json refused = json::parse(res->body);
    CHECK(refused.contains("error"));
    CHECK_FALSE(refused.contains("ok"));
    CHECK_FALSE(refused.contains("queued"));
    CHECK_FALSE(refused.contains("executed"));
    srv.stop();
}

TEST_CASE("debug commands: /text is a 202 admission that never echoes the payload") {
    debugapi::Config cfg = testConfig();
    std::mutex mutex;
    int calls = 0;
    std::string seenText;
    bool seenDone = false;
    bool accept = true;
    std::string refusal;
    debugapi::Server srv;
    srv.setTextHandler([&](const std::string& text, bool done) {
        std::lock_guard<std::mutex> lk(mutex);
        ++calls;
        seenText = text;
        seenDone = done;
        debugapi::Server::CommandAck ack;
        ack.accepted = accept;
        ack.id = accept ? 91 : 0;
        ack.error = accept ? std::string() : refusal;
        return ack;
    });
    REQUIRE(srv.start(cfg));
    httplib::Client cli("127.0.0.1", srv.port());
    addAuth(cli);

    const std::string tooLongText = std::string(ui::TextEntry::kMaxLength + 1, 'a');
    for (const std::string& bad :
         {std::string("not-json"), std::string("[]"), std::string("{}"),
          std::string(R"({"text":7})"), std::string(R"({"text":"a","done":"yes"})"),
          std::string(R"({"text":"a","what":1})"),
          json{{"text", tooLongText}}.dump()}) {
        auto res = cli.Post("/text", bad, "application/json");
        REQUIRE(res);
        CHECK(res->status == 400);
        CHECK(json::parse(res->body).contains("error"));
    }
    { std::lock_guard<std::mutex> lk(mutex); CHECK(calls == 0); }

    const std::string secret = "https://host:8090/silo?token=private-6f91";
    auto res = cli.Post("/text", json{{"text", secret}, {"done", true}}.dump(),
                        "application/json");
    REQUIRE(res);
    CHECK(res->status == 202);
    const json admitted = json::parse(res->body);
    CHECK(admitted.value("queued", false));
    CHECK(admitted.value("id", 0) == 91);
    CHECK(admitted.value("textLength", 0) == secret.size());
    CHECK(admitted.value("done", false));
    CHECK(res->body.find("private-6f91") == std::string::npos);
    CHECK(res->body.find("host:8090") == std::string::npos);
    {
        std::lock_guard<std::mutex> lk(mutex);
        CHECK(calls == 1);
        CHECK(seenText == secret);
        CHECK(seenDone);
    }

    {
        std::lock_guard<std::mutex> lk(mutex);
        accept = false;
        refusal = "no active text input";
    }
    res = cli.Post("/text", json{{"text", "private-6f91"}}.dump(), "application/json");
    REQUIRE(res);
    CHECK(res->status == 503);
    CHECK(json::parse(res->body).value("error", "") == "no active text input");
    CHECK(res->body.find("private-6f91") == std::string::npos);
    srv.stop();
}

TEST_CASE("debug commands: /text without a text handler is refused") {
    debugapi::Config cfg = testConfig();
    debugapi::Server srv;
    REQUIRE(srv.start(cfg));
    httplib::Client cli("127.0.0.1", srv.port());
    addAuth(cli);
    auto res = cli.Post("/text", R"({"text":"hello"})", "application/json");
    REQUIRE(res);
    CHECK(res->status == 503);
    CHECK(json::parse(res->body).contains("error"));
    srv.stop();
}

TEST_CASE("debug commands: /sources is a 202 admission with strict body validation") {
    debugapi::Config cfg = testConfig();
    std::mutex mutex;
    int calls = 0;
    std::string seenUri;
    bool seenAdd = false;
    bool accept = true;
    std::string refusal;
    debugapi::Server srv;
    srv.setSourceHandler([&](const std::string& uri, bool add) {
        std::lock_guard<std::mutex> lk(mutex);
        ++calls;
        seenUri = uri;
        seenAdd = add;
        debugapi::Server::CommandAck ack;
        ack.accepted = accept;
        ack.id = accept ? 42 : 0;
        ack.error = accept ? std::string() : refusal;
        return ack;
    });
    REQUIRE(srv.start(cfg));
    httplib::Client cli("127.0.0.1", srv.port());
    addAuth(cli);

    const std::string tooLarge = R"({"url":")" + std::string(5000, 'a') + "\"}";
    for (const std::string& bad : {std::string("not-json"), std::string("[]"),
                                   std::string(R"({"url":"http://h/a.mkv","remove":"http://h/a.mkv"})"),
                                   std::string("{}"), std::string(R"({"url":7})"),
                                   std::string(R"({"url":""})"),
                                   std::string(R"({"url":"http://h/a.mkv","what":1})"), tooLarge}) {
        auto res = cli.Post("/sources", bad, "application/json");
        REQUIRE(res);
        CHECK(res->status == 400);
        CHECK(json::parse(res->body).contains("error"));
    }
    { std::lock_guard<std::mutex> lk(mutex); CHECK(calls == 0); } // nothing malformed was admitted

    const std::string uri = "http://user:pw-9d2f@host/media.mkv?token=qv-77aa";
    auto res = cli.Post("/sources", json{{"url", uri}}.dump(), "application/json");
    REQUIRE(res);
    CHECK(res->status == 202);
    const json admitted = json::parse(res->body);
    CHECK(admitted.value("queued", false));
    CHECK(admitted.value("id", 0) == 42);
    {
        std::lock_guard<std::mutex> lk(mutex);
        CHECK(calls == 1);
        CHECK(seenUri == uri);
        CHECK(seenAdd);
    }

    // A refusal reason is preserved but its credential-bearing URL is redacted.
    {
        std::lock_guard<std::mutex> lk(mutex);
        accept = false;
        refusal = "source not available: " + uri;
    }
    res = cli.Post("/sources", json{{"remove", uri}}.dump(), "application/json");
    REQUIRE(res);
    CHECK(res->status == 503);
    const std::string body = res->body;
    CHECK(body.find("source not available: http://host/media.mkv?token=***") != std::string::npos);
    CHECK(body.find("pw-9d2f") == std::string::npos);
    CHECK(body.find("qv-77aa") == std::string::npos);
    srv.stop();
}

TEST_CASE("debug commands: /commands reports pending then terminal results") {
    debugapi::Config cfg = testConfig();
    std::mutex mutex;
    std::map<std::uint64_t, std::string> results; // provider answer per id
    debugapi::Server srv;
    srv.setCommandLookup([&](std::uint64_t id) {
        std::lock_guard<std::mutex> lk(mutex);
        const auto it = results.find(id);
        return it == results.end() ? std::string() : it->second;
    });
    srv.setSourceHandler([](const std::string&, bool) {
        debugapi::Server::CommandAck ack;
        ack.accepted = true;
        ack.id = 5;
        return ack;
    });
    REQUIRE(srv.start(cfg));
    httplib::Client cli("127.0.0.1", srv.port());
    addAuth(cli);

    auto res = cli.Post("/sources", R"({"url":"http://host/a.mkv"})", "application/json");
    REQUIRE(res);
    REQUIRE(res->status == 202);

    // Admitted, no result yet: pending with an explicitly unknown generation.
    res = cli.Get("/commands/5");
    REQUIRE(res);
    CHECK(res->status == 200);
    json state = json::parse(res->body);
    CHECK(state.value("id", 0) == 5);
    CHECK(state.value("state", "") == "unknown"); // never a false pending
    CHECK(state["routeGeneration"].is_null());

    // "idle" from a runtime means admitted-but-unapplied, never a final answer.
    {
        std::lock_guard<std::mutex> lk(mutex);
        results[5] = R"({"id":5,"state":"idle","error":"","routeGeneration":3})";
    }
    res = cli.Get("/commands/5");
    REQUIRE(res);
    CHECK(json::parse(res->body).value("state", "") == "pending"); // admitted, not final

    for (const char* terminal : {"applied", "rejected", "cancelled"}) {
        {
            std::lock_guard<std::mutex> lk(mutex);
            results[5] = json{{"id", 5}, {"state", terminal}, {"error", "why"}, {"routeGeneration", 9}}
                             .dump();
        }
        res = cli.Get("/commands/5");
        REQUIRE(res);
        CHECK(res->status == 200);
        state = json::parse(res->body);
        CHECK(state.value("state", "") == terminal);
        CHECK(state.value("error", "") == "why");
        CHECK(state.value("routeGeneration", 0) == 9);
    }

    // An expired result is reported for an id this server admitted...
    {
        std::lock_guard<std::mutex> lk(mutex);
        results[5] = R"({"id":5,"state":"expired","error":"result aged out","routeGeneration":11})";
        // ...and the same provider answer for an id it never admitted is not
        // evidence that the id existed.
        results[777] = R"({"id":777,"state":"expired","error":"result aged out"})";
    }
    res = cli.Get("/commands/5");
    REQUIRE(res);
    CHECK(res->status == 200);
    CHECK(json::parse(res->body).value("state", "") == "expired");
    res = cli.Get("/commands/777");
    REQUIRE(res);
    CHECK(res->status == 404);
    srv.stop();
}

TEST_CASE("debug commands: /commands carries the durability of a source result") {
    debugapi::Config cfg = testConfig();
    std::mutex mutex;
    std::map<std::uint64_t, std::string> results;
    debugapi::Server srv;
    srv.setCommandLookup([&](std::uint64_t id) {
        std::lock_guard<std::mutex> lk(mutex);
        const auto it = results.find(id);
        return it == results.end() ? std::string() : it->second;
    });
    srv.setSourceHandler([](const std::string&, bool) {
        debugapi::Server::CommandAck ack;
        ack.accepted = true;
        ack.id = 9;
        return ack;
    });
    REQUIRE(srv.start(cfg));
    httplib::Client cli("127.0.0.1", srv.port());
    addAuth(cli);
    REQUIRE(cli.Post("/sources", R"({"url":"http://host/a.mkv"})", "application/json"));

    struct Case {
        const char* state;
        bool durable; // the bit the response must carry
    };
    // Only "applied" certifies storage; a session-only or uncertain mutation
    // can never be read as stored, and a state that says nothing about storage
    // carries null instead of a comfortable true.
    for (const Case& c : {Case{"applied", true}, Case{"session-only", false},
                          Case{"durability-uncertain", false}, Case{"rejected", false}}) {
        {
            std::lock_guard<std::mutex> lk(mutex);
            results[9] = json{{"id", 9}, {"state", c.state}, {"error", ""}, {"routeGeneration", 1}}
                             .dump();
        }
        auto res = cli.Get("/commands/9");
        REQUIRE(res);
        REQUIRE(res->status == 200);
        const json body = json::parse(res->body);
        CHECK(body.value("state", "") == c.state);
        REQUIRE(body.contains("durable"));
        CHECK(body["durable"].is_boolean());
        CHECK(body["durable"].get<bool>() == c.durable);
    }

    // A key the player consumed but did not apply is a nameable outcome, not
    // an "unknown" protocol bug.
    {
        std::lock_guard<std::mutex> lk(mutex);
        results[9] = R"({"id":9,"state":"no-effect","error":"Seek refused","routeGeneration":1})";
    }
    auto res = cli.Get("/commands/9");
    REQUIRE(res);
    REQUIRE(res->status == 200);
    const json body = json::parse(res->body);
    CHECK(body.value("state", "") == "no-effect");
    CHECK(body.value("error", "") == "Seek refused");
    CHECK(body["durable"].is_null()); // a key press claims nothing about storage
    srv.stop();
}

TEST_CASE("debug commands: /state publishes the source outcome with its durability bit") {
    debugapi::Config cfg = testConfig();
    debugapi::Server srv;
    debugapi::State state;
    state.route = "sources";
    state.sources.outcome = "session-only";
    state.sources.durable = false;
    state.sources.count = 2;
    state.sources.selectedIndex = 1;
    state.sources.error = "session only: nothing durable was written";
    srv.publishState(state);
    REQUIRE(srv.start(cfg));
    httplib::Client cli("127.0.0.1", srv.port());
    addAuth(cli);

    auto res = cli.Get("/state");
    REQUIRE(res);
    REQUIRE(res->status == 200);
    const json sources = json::parse(res->body)["sources"];
    CHECK(sources.value("outcome", "") == "session-only");
    CHECK(sources["durable"] == false);
    CHECK(sources.value("count", 0) == 2);
    CHECK(sources.value("selectedIndex", 0) == 1);
    CHECK_FALSE(sources.value("error", "").empty());

    // A durable commit is the only state that says so.
    state.sources.outcome = "applied";
    state.sources.durable = true;
    state.sources.error.clear();
    srv.publishState(state);
    res = cli.Get("/state");
    REQUIRE(res);
    const json applied = json::parse(res->body)["sources"];
    CHECK(applied.value("outcome", "") == "applied");
    CHECK(applied["durable"] == true);
    srv.stop();
}

TEST_CASE("debug commands: invalid and unknown command ids") {
    debugapi::Config cfg = testConfig();
    debugapi::Server srv;
    REQUIRE(srv.start(cfg));
    httplib::Client cli("127.0.0.1", srv.port());
    addAuth(cli);

    for (const char* bad : {"/commands/abc", "/commands/-1", "/commands/12x",
                            "/commands/99999999999999999999"}) {
        auto res = cli.Get(bad);
        REQUIRE(res);
        CHECK(res->status == 400);
    }
    auto res = cli.Get("/commands/123456");
    REQUIRE(res);
    CHECK(res->status == 404); // never admitted, so not confirmable
    srv.stop();
}

TEST_CASE("debug commands: admission retention is bounded and age-expiring") {
    debugapi::Config cfg = testConfig();
    std::uint64_t nextId = 1;
    debugapi::Server srv;
    srv.setSourceHandler([&nextId](const std::string&, bool) {
        debugapi::Server::CommandAck ack;
        ack.accepted = true;
        ack.id = nextId++;
        return ack;
    });
    REQUIRE(srv.start(cfg));
    httplib::Client cli("127.0.0.1", srv.port());
    addAuth(cli);

    const std::size_t total = debugapi::Server::kMaxRetainedCommands + 1;
    for (std::size_t i = 0; i < total; ++i) {
        auto post = cli.Post("/sources", R"({"url":"http://host/a.mkv"})", "application/json");
        REQUIRE(post);
        REQUIRE(post->status == 202);
    }

    // The oldest admission is forgotten, not remembered forever.
    auto res = cli.Get("/commands/1");
    REQUIRE(res);
    CHECK(res->status == 404);
    res = cli.Get("/commands/2");
    REQUIRE(res);
    CHECK(res->status == 200);
    res = cli.Get("/commands/" + std::to_string(total));
    REQUIRE(res);
    CHECK(res->status == 200);
    CHECK(json::parse(res->body).value("state", "") == "unknown"); // never a false pending
    srv.stop();
}

TEST_CASE("debug commands: age-expired admission is no longer answerable") {
    debugapi::Config cfg = testConfig();
    cfg.commandRetention = 0s; // every admission is stale immediately
    debugapi::Server srv;
    srv.setSourceHandler([](const std::string&, bool) {
        debugapi::Server::CommandAck ack;
        ack.accepted = true;
        ack.id = 3;
        return ack;
    });
    REQUIRE(srv.start(cfg));
    httplib::Client cli("127.0.0.1", srv.port());
    addAuth(cli);

    auto post = cli.Post("/sources", R"({"url":"http://host/a.mkv"})", "application/json");
    REQUIRE(post);
    REQUIRE(post->status == 202);
    auto res = cli.Get("/commands/3");
    REQUIRE(res);
    CHECK(res->status == 404);
    srv.stop();
}

TEST_CASE("debug commands: auth failures and responses leak no credentials") {
    debugapi::Config cfg = testConfig();
    debugapi::Server srv;
    srv.setKeySubmitHandler([](ui::RemoteKey) {
        debugapi::Server::CommandAck ack;
        ack.accepted = true;
        ack.id = 8;
        return ack;
    });
    srv.setSourceHandler([](const std::string&, bool) {
        debugapi::Server::CommandAck ack;
        ack.accepted = true;
        ack.id = 9;
        return ack;
    });
    REQUIRE(srv.start(cfg));

    std::string unauthenticated;
    {
        httplib::Client anon("127.0.0.1", srv.port());
        auto res = anon.Get("/commands/9");
        REQUIRE(res);
        CHECK(res->status == 401);
        unauthenticated = res->body;
        res = anon.Post("/input", R"({"key":"enter"})", "application/json");
        REQUIRE(res);
        CHECK(res->status == 401);
        unauthenticated += res->body;
        anon.set_default_headers({{"Authorization", "Bearer wrong-token"}});
        res = anon.Get("/state");
        REQUIRE(res);
        CHECK(res->status == 401);
        unauthenticated += res->body;
    }
    CHECK(unauthenticated.find(kToken) == std::string::npos);
    CHECK(unauthenticated.find("wrong-token") == std::string::npos);

    httplib::Client cli("127.0.0.1", srv.port());
    addAuth(cli);
    const std::string uri = "http://user:pw-9d2f@host/media.mkv?token=qv-77aa";
    auto res = cli.Post("/sources", json{{"url", uri}}.dump(), "application/json");
    REQUIRE(res);
    CHECK(res->status == 202);
    res = cli.Post("/input", R"({"key":"enter"})", "application/json");
    REQUIRE(res);
    CHECK(res->status == 200);

    // Neither responses nor the server log may quote the token or the URI
    // credentials; the log names the action only.
    std::string seen = res->body;
    res = cli.Get("/state");
    REQUIRE(res);
    CHECK(res->status == 200);
    seen += res->body;
    CHECK(seen.find("sources: add queued") != std::string::npos);
    CHECK(seen.find("input: enter") != std::string::npos);
    for (const char* secret : {kToken, "pw-9d2f", "qv-77aa"})
        CHECK(seen.find(secret) == std::string::npos);
    srv.stop();
}
