#include <doctest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <unistd.h>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <httplib/httplib.h>
#include <nlohmann/json.hpp>

#include "ether/artwork.hpp"
#include "ether/catalog.hpp"
#include "ether/session.hpp"
#include "platform/debug_server.hpp"
#include "platform/shell_runtime.hpp"
#include "ui/element.hpp"
#include "ui/version_picker.hpp"

#ifndef SILO_FIXTURE_DIR
#define SILO_FIXTURE_DIR "tests/fixtures"
#endif

using namespace std::chrono_literals;
using json = nlohmann::json;

namespace {

std::string fixture(const char* name) {
    for (const std::string& base :
         {std::string(SILO_FIXTURE_DIR) + "/ether", std::string("tests/fixtures/ether"),
          std::string("/src/tests/fixtures/ether")}) {
        std::ifstream file(base + "/" + name);
        if (file) {
            std::ostringstream body;
            body << file.rdbuf();
            return body.str();
        }
    }
    return {};
}

// The captured fixture's only section is a server continue_watching row,
// which P0-4/ruling 12 drops from Home. Tests that need visible Ether Home rows
// retitle that section as an ordinary catalogue row; the contract fixture
// itself stays unchanged.
std::string normalHomeBody() {
    json doc = json::parse(fixture("home-sections.json"));
    doc["sections"][0]["id"] = "recently_added";
    doc["sections"][0]["title"] = "Recently Added";
    doc["sections"][0]["section_type"] = "recently_added";
    return doc.dump();
}

std::string homeWithTitle(const std::string& contentId, const std::string& title) {
    json doc = json::parse(normalHomeBody());
    json card = doc["sections"][0]["items"][0];
    card["content_id"] = contentId;
    card["play_content_id"] = contentId;
    card["title"] = title;
    doc["sections"][0]["items"] = json::array({card});
    doc["sections"][0]["total_count"] = 1;
    return doc.dump();
}

std::string detailWithEditions(const std::string& contentId, const std::string& title,
                               const std::vector<std::pair<std::string, std::string>>& editions) {
    json doc = json::parse(fixture("item-detail.json"));
    doc["content_id"] = contentId;
    doc["title"] = title;
    const json base = doc["versions"][0];
    json versions = json::array();
    for (const auto& [fileId, resolution] : editions) {
        json version = base;
        version["file_id"] = fileId;
        version["resolution"] = resolution;
        version["file_name"] = title + "." + resolution + ".mkv";
        versions.push_back(std::move(version));
    }
    doc["versions"] = std::move(versions);
    return doc.dump();
}

// Local fixture HTTP service: the real transport reaches it over loopback,
// never a remote server. Handlers may be replaced per case; request history is
// recorded for assertions about retries, headers and who called.
struct FixtureServer {
    FixtureServer() {
        homeBody = normalHomeBody();
        detailBody = fixture("item-detail.json");
        capBody = R"({"state":"available","allowed":true,"section_item_limit_max":100,)"
                  R"("row_item_limit_max":100,"include_items_max":4,"collection_rows":true})";
        srv.set_logger([](const httplib::Request&, const httplib::Response&) {});
        srv.Get("/api/v2/home/capabilities",
                [this](const httplib::Request& req, httplib::Response& res) {
                    {
                        std::lock_guard<std::mutex> lock(mutex);
                        ++capHits;
                        capTargets.push_back(req.target);
                    }
                    if (onCapabilities) {
                        onCapabilities(req, res);
                        return;
                    }
                    res.set_content(capBody, "application/json");
                });
        srv.Get("/api/v2/home/sections", [this](const httplib::Request& req, httplib::Response& res) {
            {
                std::lock_guard<std::mutex> lock(mutex);
                paths.push_back(req.path);
                sectionTargets.push_back(req.target);
                auths.push_back(req.get_header_value("Authorization"));
                profiles.push_back(req.get_header_value("X-Profile-Id"));
                ++homeHits;
            }
            if (onHome) {
                onHome(req, res);
                return;
            }
            res.set_content(homeBody, "application/json");
        });
        srv.Get(R"(/api/v2/catalog/items/([^/]+))",
                 [this](const httplib::Request& req, httplib::Response& res) {
                     {
                         std::lock_guard<std::mutex> lock(mutex);
                         paths.push_back(req.path);
                         detailTargets.push_back(req.target);
                         ++detailHits;
                     }
                     if (onDetail) {
                         onDetail(req, res);
                         return;
                     }
                     res.set_content(detailBody, "application/json");
                 });
    }
    ~FixtureServer() { stop(); }
    bool start() {
        port = srv.bind_to_any_port("127.0.0.1");
        if (port <= 0) return false;
        thread = std::thread([this] { srv.listen_after_bind(); });
        srv.wait_until_ready();
        return true;
    }
    void stop() {
        srv.stop();
        if (thread.joinable()) thread.join();
    }
    std::string baseUrl() const { return "http://127.0.0.1:" + std::to_string(port); }

    httplib::Server srv;
    std::thread thread;
    int port = -1;
    std::mutex mutex;
    std::vector<std::string> paths;
    std::vector<std::string> sectionTargets;
    std::vector<std::string> capTargets;
    std::vector<std::string> detailTargets;
    std::vector<std::string> auths;
    std::vector<std::string> profiles;
    int homeHits = 0;
    int detailHits = 0;
    int capHits = 0;
    std::string homeBody;
    std::string detailBody;
    std::string capBody;
    std::function<void(const httplib::Request&, httplib::Response&)> onHome;
    std::function<void(const httplib::Request&, httplib::Response&)> onDetail;
    std::function<void(const httplib::Request&, httplib::Response&)> onCapabilities;
};

ether::EtherSettings settingsFor(const std::string& baseUrl, const std::string& profileId) {
    ether::EtherSettings settings;
    settings.baseUrl = baseUrl;
    settings.token = "FIXTURE-TOKEN-abc";
    settings.profileId = profileId;
    settings.serverId = "server-fixture";
    settings.accountId = "account-fixture";
    settings.clientName = "silo-webos-native";
    settings.clientVersion = "0.1.0";
    settings.deviceId = "fixture-tv";
    settings.devicePlatform = "webos";
    return settings;
}

ether::Transport loopbackTransport() {
    return [](const ether::HttpRequest& request) {
        return ether::perform(request, ether::HttpLimits{}, request.cancel);
    };
}

ether::EtherSession sessionFor(FixtureServer& server, const std::string& profileId) {
    return ether::EtherSession(loopbackTransport(), settingsFor(server.baseUrl(), profileId));
}

void press(platform::ShellRuntime& rt, ui::RemoteKey key) {
    std::string error;
    const std::uint64_t id =
        rt.submit(platform::ShellRuntime::CommandOp::Key, key, {}, error);
    REQUIRE(id != 0);
    for (int i = 0; i < 200; ++i) {
        rt.step(ui::FrameTime{});
        const auto result = rt.completion(id);
        if (result.state != platform::ShellRuntime::CommandResult::State::Pending &&
            result.state != platform::ShellRuntime::CommandResult::State::Idle)
            return;
        std::this_thread::sleep_for(1ms);
    }
    FAIL("command did not settle");
}

template <typename Predicate>
bool waitFor(platform::ShellRuntime& rt, Predicate predicate,
             std::chrono::milliseconds timeout = 3000ms) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        rt.step(ui::FrameTime{});
        if (predicate()) return true;
        std::this_thread::sleep_for(5ms);
    }
    rt.step(ui::FrameTime{});
    return predicate();
}

std::string elementText(const platform::ShellRuntime& rt, const std::string& id) {
    const ui::Element* element = ui::findElement(rt.root(), id);
    return element ? element->text : std::string();
}

const debugapi::Element* stateElement(const debugapi::State& state, const std::string& id) {
    for (const debugapi::Element& element : state.elements)
        if (element.id == id) return &element;
    return nullptr;
}

bool anyElementTextContains(const debugapi::State& state, const std::string& needle) {
    for (const debugapi::Element& element : state.elements)
        if (element.text.find(needle) != std::string::npos) return true;
    return false;
}

std::string etherRowId(const std::string& contentId, const std::string& fileId) {
    return ui::VersionPicker::rowIdFor("ether:" + contentId + ":" + fileId);
}

std::string autoRowId() { return ui::VersionPicker::rowIdFor("ether:auto"); }

json catalogueState(platform::ShellRuntime& rt) {
    const debugapi::State state = rt.snapshot(0, 0);
    const json player = json::parse(state.player);
    return player.value("catalogue", json::object());
}

} // namespace

TEST_CASE("ether-catalog: cache scopes separate server/account/profile from local-only") {
    const ether::EtherSettings a = settingsFor("https://ether.example:8090/silo", "profile-a");
    ether::EtherSettings b = a;
    b.profileId = "profile-b";
    ether::EtherSettings otherAccount = a;
    otherAccount.accountId = "account-other";
    ether::EtherSettings otherServer = a;
    otherServer.serverId = "server-other";

    const ether::CatalogueScope scopeA = ether::catalogueScopeFor(a);
    const ether::CatalogueScope scopeB = ether::catalogueScopeFor(b);
    CHECK_FALSE(scopeA.localOnly);
    CHECK(scopeA.key() != scopeB.key());
    CHECK(scopeA.key() != ether::catalogueScopeFor(otherAccount).key());
    CHECK(scopeA.key() != ether::catalogueScopeFor(otherServer).key());
    CHECK(scopeA.key().find("server-fixture") != std::string::npos);
    CHECK(scopeA.key().find("account-fixture") != std::string::npos);
    CHECK(scopeA.key().find("profile-a") != std::string::npos);

    const ether::CatalogueScope local = ether::catalogueScopeFor(ether::EtherSettings{});
    CHECK(local.localOnly);
    CHECK(local.key() == "local-only");
    CHECK(local.key() != scopeA.key());
}

#ifdef SILO_HAVE_LIBCURL

TEST_CASE("ether-catalog: fixture catalogue loads on Home and Detail with real metadata") {
    FixtureServer server;
    REQUIRE(server.start());
    platform::ShellRuntime rt(ui::FrameTime{});
    rt.setEtherSession(sessionFor(server, "profile-a"));

    // Immediately after handing the session over, the state is loading and no
    // blocking request has run on this thread.
    CHECK(elementText(rt, "home-ether-status") == "Ether: loading");
    CHECK(elementText(rt, "topbar-ether-status") == "loading");
    REQUIRE(waitFor(rt, [&] {
        return elementText(rt, "home-ether-status") == "Ether: loaded(2)";
    }));
    CHECK(elementText(rt, "topbar-ether-status") == "loaded");

    const debugapi::State homeState = rt.snapshot(0, 0);
    CHECK(homeState.rails == std::vector<std::string>{"home-ether-rail-recently_added"});
    REQUIRE(stateElement(homeState, "home-ether-0-0") != nullptr);
    CHECK(stateElement(homeState, "home-ether-0-0")->text == "Sanitized Movie");
    CHECK(stateElement(homeState, "home-ether-0-1")->text == "Sanitized Series");
    CHECK(stateElement(homeState, "home-ether-title-recently_added")->text == "Recently Added");
    CHECK(catalogueState(rt)["state"] == "loaded");
    CHECK(catalogueState(rt)["count"] == 2);

    // Walk from the empty Home action card into the Ether rail and open the
    // first catalogue title through the ordinary Open route.
    CHECK(rt.focusedId() == "home-ether-0-0");
    press(rt, ui::RemoteKey::Enter);
    REQUIRE(rt.route() == "detail");

    REQUIRE(waitFor(rt, [&] {
        return elementText(rt, etherRowId("00000000000000010000000000002a2f", "9001")).find("2160p") !=
               std::string::npos;
    }));
    CHECK(elementText(rt, "detail-title") == "Sanitized Movie");
    // Metadata comes from the fixture's versions[0], not from a guess.
    const std::string row = elementText(rt, etherRowId("00000000000000010000000000002a2f", "9001"));
    CHECK(row.find("hevc/eac3") != std::string::npos);
    CHECK(row.find("HDR") != std::string::npos);
    CHECK(row.find("mkv") != std::string::npos);
    CHECK(row.find("2h 18m") != std::string::npos);
    CHECK(row.find("19 GB") != std::string::npos);
    CHECK(row.find("18 Mbps") != std::string::npos);
    CHECK(row.find("Sanitized.Movie.2019.2160p.mkv") != std::string::npos);
    // A single exact edition is metadata only, never advertised as playable,
    // and there is no Play action in this build.
    CHECK(row.find("available to try") == std::string::npos);
    CHECK(row.find("Metadata only") != std::string::npos);
    CHECK(row.find(ether::kCataloguePlayReasonCode) != std::string::npos);
    CHECK(ui::findElement(rt.root(), "detail-play") == nullptr);
    const ui::Element* versionRow =
        ui::findElement(rt.root(), etherRowId("00000000000000010000000000002a2f", "9001"));
    REQUIRE(versionRow != nullptr);
    CHECK_FALSE(versionRow->focusable);
    CHECK(rt.takePendingOpen().has_value() == false);

    {
        std::lock_guard<std::mutex> lock(server.mutex);
        REQUIRE(server.homeHits == 1);
        REQUIRE(server.detailHits == 1);
        CHECK(server.paths[0] == "/api/v2/home/sections");
        CHECK(server.paths[1] ==
              "/api/v2/catalog/items/00000000000000010000000000002a2f");
        CHECK(server.auths[0] == "Bearer FIXTURE-TOKEN-abc");
        CHECK(server.profiles[0] == "profile-a");
    }
}

TEST_CASE("ether-catalog: Ether down leaves Home and manually added links usable") {
    FixtureServer dead;
    REQUIRE(dead.start());
    const std::string baseUrl = dead.baseUrl();
    dead.stop(); // the local fixture no longer answers: connection refused

    namespace fs = std::filesystem;
    const fs::path list =
        fs::temp_directory_path() / ("silo-ether-down-" + std::to_string(::getpid()) + ".json");
    std::ofstream(list) << "{\"version\":1,\"sources\":[{\"uri\":\"http://host/manual.mkv\"}]}";
    {
        platform::ShellRuntime rt(ui::FrameTime{}, list.string());
        rt.setEtherSession(ether::EtherSession(
            loopbackTransport(), settingsFor(baseUrl, "profile-a")));
        REQUIRE(waitFor(rt, [&] {
            return elementText(rt, "home-ether-status").find("offline") != std::string::npos;
        }));
        const std::string status = elementText(rt, "home-ether-status");
        CHECK(status.find("transport") != std::string::npos);
        CHECK(elementText(rt, "topbar-ether-status") == "offline");
        CHECK(catalogueState(rt)["state"] == "offline");
        CHECK(catalogueState(rt)["reasonCode"] == "transport");

        // Saved links are still on Home and still openable.
        const debugapi::State state = rt.snapshot(0, 0);
        REQUIRE(stateElement(state, "home-ra-0") != nullptr);
        CHECK(state.rails == std::vector<std::string>{"home-ra-rail"});
        CHECK(rt.openSavedSource("http://host/manual.mkv"));
        const auto opened = rt.takePendingOpen();
        REQUIRE(opened.has_value());
        CHECK(opened->uri == "http://host/manual.mkv");
    }
    std::error_code ec;
    fs::remove(list, ec);
}

TEST_CASE("ether-catalog: unauthorized names the reason and never retries in a storm") {
    FixtureServer server;
    server.onHome = [](const httplib::Request&, httplib::Response& res) {
        res.status = 401;
        res.set_content(
            R"({"type":"https://siloserver.org/docs/api/v2/problems/unauthorized",)"
            R"("title":"Unauthorized","status":401,"detail":"The credential was not accepted."})",
            "application/problem+json");
    };
    REQUIRE(server.start());
    platform::ShellRuntime rt(ui::FrameTime{});
    rt.setEtherSession(sessionFor(server, "profile-a"));
    REQUIRE(waitFor(rt, [&] {
        return elementText(rt, "home-ether-status").find("unauthorized") != std::string::npos;
    }));
    CHECK(elementText(rt, "home-ether-status") == "Ether: unauthorized (http_401)");
    CHECK(elementText(rt, "topbar-ether-status") == "unauthorized");
    CHECK(catalogueState(rt)["state"] == "unauthorized");
    CHECK(catalogueState(rt)["reasonCode"] == "http_401");

    // Stepping frames must not turn an auth refusal into a retry loop.
    for (int i = 0; i < 20; ++i) {
        rt.step(ui::FrameTime{});
        std::this_thread::sleep_for(5ms);
    }
    {
        std::lock_guard<std::mutex> lock(server.mutex);
        CHECK(server.homeHits == 1);
    }
}

TEST_CASE("ether-catalog: a profile switch cancels in-flight work and drops the late answer") {
    FixtureServer server;
    std::mutex gateMutex;
    std::condition_variable gateCv;
    bool releaseA = false;
    std::atomic<bool> startedA{false};
    server.onHome = [&](const httplib::Request& req, httplib::Response& res) {
        if (req.get_header_value("X-Profile-Id") == "profile-a") {
            startedA.store(true);
            std::unique_lock<std::mutex> lock(gateMutex);
            gateCv.wait_for(lock, 5s, [&] { return releaseA; });
            res.set_content(homeWithTitle("content-a", "Profile A Title"), "application/json");
            return;
        }
        res.set_content(homeWithTitle("content-b", "Profile B Title"), "application/json");
    };
    REQUIRE(server.start());

    std::atomic<bool> sawCancelOnA{false};
    std::atomic<bool> aReturned{false};
    // Deliberately ignores the stop token: the late answer still arrives, so
    // the generation/scope guard is what must discard it.
    auto transport = [&](const ether::HttpRequest& request) {
        const ether::HttpResponse response =
            ether::perform(request, ether::HttpLimits{}, std::stop_token{});
        if (request.identity.profileId == "profile-a") {
            sawCancelOnA.store(request.cancel.stop_requested());
            aReturned.store(true);
        }
        return response;
    };

    platform::ShellRuntime rt(ui::FrameTime{});
    rt.setEtherSession(ether::EtherSession(transport, settingsFor(server.baseUrl(), "profile-a")));
    const auto deadline = std::chrono::steady_clock::now() + 3s;
    while (!startedA.load() && std::chrono::steady_clock::now() < deadline) {
        rt.step(ui::FrameTime{});
        std::this_thread::sleep_for(5ms);
    }
    REQUIRE(startedA.load());

    // Switch profile while A is still in flight: A's generation is stale and
    // its stop token fired, even though the transport will answer late.
    rt.setEtherSession(ether::EtherSession(transport, settingsFor(server.baseUrl(), "profile-b")));
    rt.step(ui::FrameTime{});
    CHECK(elementText(rt, "home-ether-status") == "Ether: loading");
    CHECK_FALSE(anyElementTextContains(rt.snapshot(0, 0), "Profile A Title"));

    {
        std::lock_guard<std::mutex> lock(gateMutex);
        releaseA = true;
    }
    gateCv.notify_all();
    REQUIRE(waitFor(rt, [&] {
        return elementText(rt, "home-ether-status") == "Ether: loaded(1)";
    }));
    CHECK(sawCancelOnA.load());
    CHECK(elementText(rt, "home-ether-0-0") == "Profile B Title");
    CHECK_FALSE(anyElementTextContains(rt.snapshot(0, 0), "Profile A Title"));
    CHECK(catalogueState(rt)["scopeKey"].get<std::string>().find("profile-b") !=
          std::string::npos);
    {
        std::lock_guard<std::mutex> lock(server.mutex);
        REQUIRE(server.profiles.size() == 2);
        CHECK(server.profiles[0] == "profile-a");
        CHECK(server.profiles[1] == "profile-b");
    }
}

TEST_CASE("ether-catalog: no request is made from the frame thread") {
    FixtureServer server;
    std::atomic<bool> release{false};
    std::atomic<int> hits{0};
    server.onHome = [&](const httplib::Request&, httplib::Response& res) {
        hits.fetch_add(1);
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (!release.load() && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(5ms);
        res.set_content(server.homeBody, "application/json");
    };
    REQUIRE(server.start());

    platform::ShellRuntime rt(ui::FrameTime{});
    // Stepping frames before any configured session makes no fixture request.
    for (int i = 0; i < 5; ++i) rt.step(ui::FrameTime{});
    CHECK(hits.load() == 0);

    const std::thread::id frameThread = std::this_thread::get_id();
    std::mutex threadMutex;
    std::thread::id transportThread;
    std::atomic<bool> transportCalled{false};
    auto transport = [&](const ether::HttpRequest& request) {
        {
            std::lock_guard<std::mutex> lock(threadMutex);
            transportThread = std::this_thread::get_id();
        }
        transportCalled.store(true);
        return ether::perform(request, ether::HttpLimits{}, request.cancel);
    };
    rt.setEtherSession(ether::EtherSession(transport, settingsFor(server.baseUrl(), "profile-a")));

    // The frame loop keeps running while the fixture holds the response open;
    // a blocking request here would take the fixture's 5 s wait.
    const auto started = std::chrono::steady_clock::now();
    for (int i = 0; i < 20; ++i) rt.step(ui::FrameTime{});
    const auto elapsed = std::chrono::steady_clock::now() - started;
    CHECK(elapsed < 500ms);
    CHECK(elementText(rt, "home-ether-status") == "Ether: loading");

    const auto deadline = std::chrono::steady_clock::now() + 3s;
    while (!transportCalled.load() && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(5ms);
    REQUIRE(transportCalled.load());
    {
        std::lock_guard<std::mutex> lock(threadMutex);
        CHECK(transportThread != frameThread);
    }
    release.store(true);
    REQUIRE(waitFor(rt, [&] {
        return elementText(rt, "home-ether-status") == "Ether: loaded(2)";
    }));
}

TEST_CASE("ether-catalog: the token never appears in /state or /diagnostics") {
    const std::string token = "SECRET-TOKEN-XYZ-987";
    FixtureServer server;
    server.onHome = [&](const httplib::Request&, httplib::Response& res) {
        res.status = 503;
        res.set_content(
            json{{"type", "https://siloserver.org/docs/api/v2/problems/unavailable"},
                 {"title", "Unavailable"},
                 {"status", 503},
                 {"detail", "upstream refused credential " + token}}
                .dump(),
            "application/problem+json");
    };
    REQUIRE(server.start());
    ether::EtherSettings settings = settingsFor(server.baseUrl(), "profile-a");
    settings.token = token;

    platform::ShellRuntime rt(ui::FrameTime{});
    rt.setEtherSession(ether::EtherSession(loopbackTransport(), settings));
    REQUIRE(waitFor(rt, [&] {
        return elementText(rt, "home-ether-status").find("offline") != std::string::npos;
    }));
    const std::string status = elementText(rt, "home-ether-status");
    CHECK(status.find(token) == std::string::npos);

    debugapi::Config cfg;
    cfg.enabled = true;
    cfg.token = "t";
    cfg.port = 0;
    debugapi::Server srv;
    srv.publishState(rt.snapshot(0, 0));
    REQUIRE(srv.start(cfg));
    httplib::Client cli("127.0.0.1", srv.port());
    cli.set_default_headers({{"Authorization", "Bearer t"}});
    auto res = cli.Get("/state");
    REQUIRE(res);
    CHECK(res->body.find(token) == std::string::npos);
    CHECK(res->body.find("***") != std::string::npos);
    res = cli.Get("/diagnostics");
    REQUIRE(res);
    CHECK(res->body.find(token) == std::string::npos);
    srv.stop();
}

TEST_CASE("ether-catalog: a multi-edition catalogue row offers no direct Play") {
    FixtureServer server;
    server.homeBody = homeWithTitle("content-multi", "Multi Edition Film");
    server.detailBody = detailWithEditions(
        "content-multi", "Multi Edition Film", {{"9001", "2160p"}, {"9002", "1080p"}});
    REQUIRE(server.start());

    platform::ShellRuntime rt(ui::FrameTime{});
    rt.setEtherSession(sessionFor(server, "profile-a"));
    REQUIRE(waitFor(rt, [&] {
        return elementText(rt, "home-ether-status") == "Ether: loaded(1)";
    }));
    CHECK(rt.focusedId() == "home-ether-0-0");
    press(rt, ui::RemoteKey::Enter);
    REQUIRE(rt.route() == "detail");
    REQUIRE(waitFor(rt, [&] {
        return elementText(rt, etherRowId("content-multi", "9002")).find("1080p") !=
               std::string::npos;
    }));

    CHECK(elementText(rt, "detail-title") == "Multi Edition Film");
    CHECK(ui::findElement(rt.root(), "detail-play") == nullptr);
    const std::string first = elementText(rt, etherRowId("content-multi", "9001"));
    const std::string second = elementText(rt, etherRowId("content-multi", "9002"));
    CHECK(first.find("2160p") != std::string::npos);
    CHECK(second.find("1080p") != std::string::npos);
    CHECK(first.find(ether::kCataloguePlayReasonCode) != std::string::npos);
    CHECK(second.find(ether::kCataloguePlayReasonCode) != std::string::npos);
    // Neither edition is advertised as directly playable or silently picked.
    CHECK(first.find("available to try") == std::string::npos);
    CHECK(second.find("available to try") == std::string::npos);
    for (const std::string& id :
         {etherRowId("content-multi", "9001"), etherRowId("content-multi", "9002")}) {
        const ui::Element* row = ui::findElement(rt.root(), id);
        REQUIRE(row != nullptr);
        CHECK_FALSE(row->focusable);
    }
    CHECK_FALSE(rt.takePendingOpen().has_value());
}

TEST_CASE("p0-4 ether rows preserve section order, labels, cap and per-row dedupe") {
    FixtureServer server;
    json doc = json::parse(normalHomeBody());
    const json baseSection = doc["sections"][0];
    const json baseCard = baseSection["items"][0];
    auto makeCard = [&](const std::string& id, const std::string& title) {
        json card = baseCard;
        card["content_id"] = id;
        card["play_content_id"] = id;
        card["title"] = title;
        return card;
    };
    auto makeSection = [&](const std::string& id, const std::string& title,
                           const std::string& type, json items) {
        json section = baseSection;
        section["id"] = id;
        section["title"] = title;
        section["section_type"] = type;
        section["items"] = std::move(items);
        section["total_count"] = static_cast<int>(section["items"].size());
        return section;
    };
    json movies = json::array();
    for (int i = 0; i < 22; ++i)
        movies.push_back(makeCard("movie-" + std::to_string(i), "Movie " + std::to_string(i)));
    movies.push_back(makeCard("movie-0", "Duplicate Movie 0"));
    json shows = json::array({makeCard("show-0", "Show 0"), makeCard("show-1", "Show 1")});
    json dropped = json::array({makeCard("server-cw", "Server Continue")});
    doc["sections"] = json::array({
        makeSection("continue", "Continue Watching", "continue_watching", dropped),
        makeSection("movies", "Movies", "movies", movies),
        makeSection("returning", "Returning Shows", "returning_shows", dropped),
        makeSection("shows", "Shows", "shows", shows),
    });
    server.homeBody = doc.dump();
    REQUIRE(server.start());
    platform::ShellRuntime rt(ui::FrameTime{});
    rt.setEtherSession(sessionFor(server, "profile-a"));
    REQUIRE(waitFor(rt, [&] {
        return elementText(rt, "home-ether-status").find("loaded") != std::string::npos;
    }));
    const debugapi::State state = rt.snapshot(0, 0);
    CHECK(state.rails ==
          std::vector<std::string>{"home-ether-rail-movies", "home-ether-rail-shows"});
    CHECK(stateElement(state, "home-ether-rail-continue") == nullptr);
    CHECK(stateElement(state, "home-ether-rail-returning") == nullptr);
    CHECK_FALSE(anyElementTextContains(state, "Continue Watching"));
    CHECK_FALSE(anyElementTextContains(state, "RETURNING SHOWS"));
    REQUIRE(stateElement(state, "home-ether-0-0") != nullptr);
    CHECK(stateElement(state, "home-ether-0-0")->text == "Movie 0");
    CHECK(stateElement(state, "home-ether-title-movies")->text == "Movies");
    CHECK(rt.focusedId() == "home-ether-0-0");
    // 22 unique + duplicate cap at 20 cards in row 0; duplicate dropped.
    for (int i = 1; i < 20; ++i) press(rt, ui::RemoteKey::Right);
    CHECK(rt.focusedId() == "home-ether-0-19");
    press(rt, ui::RemoteKey::Right);
    CHECK(rt.focusedId() == "home-ether-0-19");
    press(rt, ui::RemoteKey::Down);
    CHECK(rt.focusedId() == "home-ether-1-1");
    CHECK(elementText(rt, "home-ether-title-shows") == "Shows");
    press(rt, ui::RemoteKey::Up);
    CHECK(rt.focusedId() == "home-ether-0-19"); // remembered item in Movies
    CHECK(ui::validateElementIds(rt.root()));
}

TEST_CASE("p0-10 search includes cached Ether titles and opens their Detail") {
    FixtureServer server;
    REQUIRE(server.start());
    platform::ShellRuntime rt(ui::FrameTime{});
    rt.setEtherSession(sessionFor(server, "profile-a"));
    REQUIRE(waitFor(rt, [&] {
        return elementText(rt, "home-ether-status") == "Ether: loaded(2)";
    }));
    REQUIRE(rt.openSearch());
    std::string error;
    REQUIRE(rt.commitSearchText("Sanitized", error));
    CHECK(error.empty());
    CHECK(anyElementTextContains(rt.snapshot(0, 0), "Ether catalogue - cached (remote)"));
    // Focus the Results action, enter the first result, and open its Detail.
    for (int i = 0; i < 4; ++i) press(rt, ui::RemoteKey::Down);
    for (int i = 0; i < 3; ++i) press(rt, ui::RemoteKey::Right);
    REQUIRE(rt.focusedId() == "search-results");
    press(rt, ui::RemoteKey::Enter);
    REQUIRE(rt.focusedId().rfind("search-result-", 0) == 0);
    press(rt, ui::RemoteKey::Enter);
    CHECK(rt.route() == "detail");
    CHECK(elementText(rt, "detail-title") == "Sanitized Movie");
    press(rt, ui::RemoteKey::Back);
    CHECK(rt.route() == "search");
    CHECK(elementText(rt, "search-query").find("Sanitized") != std::string::npos);
}



TEST_CASE("p0-4 capabilities gate item_limit and retry once on unsupported 422") {
    SUBCASE("section_item_limit_max >= 20 requests item_limit=20") {
        FixtureServer server;
        REQUIRE(server.start());
        platform::ShellRuntime rt(ui::FrameTime{});
        rt.setEtherSession(sessionFor(server, "profile-a"));
        REQUIRE(waitFor(rt, [&] {
            return elementText(rt, "home-ether-status") == "Ether: loaded(2)";
        }));
        {
            std::lock_guard<std::mutex> lock(server.mutex);
            REQUIRE(server.capHits == 1);
            CHECK(server.capTargets[0] == "/api/v2/home/capabilities");
            REQUIRE(server.sectionTargets.size() == 1);
            CHECK(server.sectionTargets[0] == "/api/v2/home/sections?item_limit=20");
        }
    }

    SUBCASE("section_item_limit_max < 20 omits item_limit") {
        FixtureServer server;
        server.capBody = R"({"state":"available","allowed":true,"section_item_limit_max":10,)"
                         R"("row_item_limit_max":10,"include_items_max":4,"collection_rows":false})";
        REQUIRE(server.start());
        platform::ShellRuntime rt(ui::FrameTime{});
        rt.setEtherSession(sessionFor(server, "profile-a"));
        REQUIRE(waitFor(rt, [&] {
            return elementText(rt, "home-ether-status") == "Ether: loaded(2)";
        }));
        std::lock_guard<std::mutex> lock(server.mutex);
        CHECK(server.capHits == 1);
        REQUIRE(server.sectionTargets.size() == 1);
        CHECK(server.sectionTargets[0] == "/api/v2/home/sections");
    }

    SUBCASE("missing capabilities endpoint still loads Home without item_limit") {
        FixtureServer server;
        server.onCapabilities = [](const httplib::Request&, httplib::Response& res) {
            res.status = 404;
            res.set_content(R"({"title":"Not Found","status":404})", "application/problem+json");
        };
        REQUIRE(server.start());
        platform::ShellRuntime rt(ui::FrameTime{});
        rt.setEtherSession(sessionFor(server, "profile-a"));
        REQUIRE(waitFor(rt, [&] {
            return elementText(rt, "home-ether-status") == "Ether: loaded(2)";
        }));
        std::lock_guard<std::mutex> lock(server.mutex);
        CHECK(server.capHits == 1);
        REQUIRE(server.sectionTargets.size() == 1);
        CHECK(server.sectionTargets[0] == "/api/v2/home/sections");
    }

    for (const char* needle : {"query.item_limit", "unknown_parameter"}) {
        CAPTURE(needle);
        FixtureServer server;
        std::atomic<int> sectionCalls{0};
        server.onHome = [&](const httplib::Request& req, httplib::Response& res) {
            sectionCalls.fetch_add(1);
            if (req.target.find("item_limit") != std::string::npos) {
                res.status = 422;
                res.set_content(
                    json{{"type", "https://siloserver.org/docs/api/v2/problems/validation_failed"},
                         {"title", "Validation failed"},
                         {"status", 422},
                         {"detail", std::string("unknown_parameter: ") + needle}}
                        .dump(),
                    "application/problem+json");
                return;
            }
            res.set_content(homeWithTitle("plain-home", "Plain Home"), "application/json");
        };
        REQUIRE(server.start());
        platform::ShellRuntime rt(ui::FrameTime{});
        rt.setEtherSession(sessionFor(server, "profile-a"));
        REQUIRE(waitFor(rt, [&] {
            return elementText(rt, "home-ether-status") == "Ether: loaded(1)";
        }));
        CHECK(elementText(rt, "home-ether-0-0") == "Plain Home");
        for (int i = 0; i < 10; ++i) {
            rt.step(ui::FrameTime{});
            std::this_thread::sleep_for(2ms);
        }
        CHECK(sectionCalls.load() == 2);
        const debugapi::State state = rt.snapshot(0, 0);
        CHECK(stateElement(state, "home-ether-0-0")->text == "Plain Home");
        {
            std::lock_guard<std::mutex> lock(server.mutex);
            CHECK(server.capHits == 1);
            REQUIRE(server.sectionTargets.size() == 2);
            CHECK(server.sectionTargets[0].
                  find("/api/v2/home/sections?item_limit=20") != std::string::npos);
            CHECK(server.sectionTargets[1] == "/api/v2/home/sections");
        }
    }
}

TEST_CASE("p0-4 home capabilities are probed once per scope and cached") {
    FixtureServer server;
    REQUIRE(server.start());
    ether::CatalogueService catalogue;
    auto waitHomeResult = [&](std::size_t expectedIndex) -> ether::CatalogueResult {
        const auto deadline = std::chrono::steady_clock::now() + 3s;
        while (std::chrono::steady_clock::now() < deadline) {
            if (std::optional<ether::CatalogueResult> result = catalogue.poll()) {
                if (result->kind == ether::CatalogueRequestKind::Home) return *result;
            }
            std::this_thread::sleep_for(5ms);
        }
        FAIL("catalogue Home result did not arrive");
        return {};
    };
    catalogue.applySession(sessionFor(server, "profile-a"));
    ether::CatalogueResult result = waitHomeResult(0);
    REQUIRE(result.ok());
    CHECK(result.generation == catalogue.generation());
    CHECK(result.requestId != 0);
    {
        std::lock_guard<std::mutex> lock(server.mutex);
        CHECK(server.capHits == 1);
    }
    REQUIRE(catalogue.requestHome() != 0);
    REQUIRE(waitHomeResult(1).ok());
    {
        std::lock_guard<std::mutex> lock(server.mutex);
        CHECK(server.capHits == 1);
        CHECK(server.sectionTargets.size() == 2);
    }
    catalogue.applySession(sessionFor(server, "profile-b"));
    REQUIRE(waitHomeResult(2).ok());
    {
        std::lock_guard<std::mutex> lock(server.mutex);
        CHECK(server.capHits == 2); // a new profile scope probes once
    }
    // Returning to a cached scope keeps its remembered capability answer.
    catalogue.applySession(sessionFor(server, "profile-a"));
    REQUIRE(waitHomeResult(3).ok());
    {
        std::lock_guard<std::mutex> lock(server.mutex);
        CHECK(server.capHits == 2);
        CHECK(server.sectionTargets.size() == 4);
    }
}

TEST_CASE("m4 same-scope credential replacement clears cached results and fences late Home") {
    FixtureServer server;
    std::mutex gateMutex;
    std::condition_variable gateCv;
    bool releaseOld = false;
    std::atomic<bool> startedOld{false};
    server.onHome = [&](const httplib::Request& req, httplib::Response& res) {
        if (req.get_header_value("Authorization") == "Bearer OLD-TOKEN") {
            startedOld.store(true);
            std::unique_lock<std::mutex> lock(gateMutex);
            gateCv.wait_for(lock, 5s, [&] { return releaseOld; });
            res.set_content(homeWithTitle("content-old", "Old Credential Home"), "application/json");
            return;
        }
        res.set_content(homeWithTitle("content-new", "New Credential Home"), "application/json");
    };
    REQUIRE(server.start());
    auto transport = [&](const ether::HttpRequest& request) {
        // Ignore cancellation on purpose: the late answer must be discarded by
        // the generation/scope/request-id fence, not by luck of transport stop.
        return ether::perform(request, ether::HttpLimits{}, std::stop_token{});
    };

    ether::EtherSettings oldSettings = settingsFor(server.baseUrl(), "profile-a");
    oldSettings.token = "OLD-TOKEN";
    platform::ShellRuntime rt(ui::FrameTime{});
    rt.setEtherSession(ether::EtherSession(transport, oldSettings));
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (!startedOld.load() && std::chrono::steady_clock::now() < deadline) {
        rt.step(ui::FrameTime{});
        std::this_thread::sleep_for(5ms);
    }
    REQUIRE(startedOld.load());

    ether::EtherSettings newSettings = oldSettings;
    newSettings.token = "NEW-TOKEN";
    rt.setEtherSession(ether::EtherSession(transport, newSettings));
    CHECK(rt.etherProfileScope() == ether::catalogueScopeFor(oldSettings).key());
    // The old in-flight request is released late; the new session's Home
    // result must be the only one that lands.
    {
        std::lock_guard<std::mutex> lock(gateMutex);
        releaseOld = true;
    }
    gateCv.notify_all();
    REQUIRE(waitFor(rt, [&] {
        return elementText(rt, "home-ether-status") == "Ether: loaded(1)";
    }));
    CHECK(elementText(rt, "home-ether-0-0") == "New Credential Home");
    for (int i = 0; i < 10; ++i) {
        rt.step(ui::FrameTime{});
        std::this_thread::sleep_for(2ms);
    }
    CHECK_FALSE(anyElementTextContains(rt.snapshot(0, 0), "Old Credential Home"));

    SUBCASE("a result already published but unpolled is cleared by credential change") {
        FixtureServer fast;
        fast.onHome = [&](const httplib::Request& req, httplib::Response& res) {
            if (req.get_header_value("Authorization") == "Bearer OLD-TOKEN")
                res.set_content(homeWithTitle("old-cached", "Old Published"), "application/json");
            else
                res.set_content(homeWithTitle("new-cached", "New Published"), "application/json");
        };
        REQUIRE(fast.start());
        std::atomic<bool> oldReturned{false};
        auto trackingTransport = [&](const ether::HttpRequest& request) {
            const ether::HttpResponse response =
                ether::perform(request, ether::HttpLimits{}, std::stop_token{});
            if (request.identity.bearerToken == "OLD-TOKEN" &&
                request.url.find("/api/v2/home/sections") != std::string::npos)
                oldReturned.store(true);
            return response;
        };
        ether::EtherSettings first = settingsFor(fast.baseUrl(), "profile-a");
        first.token = "OLD-TOKEN";
        platform::ShellRuntime freshRt(ui::FrameTime{});
        freshRt.setEtherSession(ether::EtherSession(trackingTransport, first));
        const auto returnedDeadline = std::chrono::steady_clock::now() + 3s;
        while (!oldReturned.load() && std::chrono::steady_clock::now() < returnedDeadline)
            std::this_thread::sleep_for(2ms);
        REQUIRE(oldReturned.load());
        // Let the worker finish publishing into its result queue, but do not
        // step the frame thread yet, then replace the same-scope credential.
        std::this_thread::sleep_for(20ms);
        ether::EtherSettings second = first;
        second.token = "NEW-TOKEN";
        freshRt.setEtherSession(ether::EtherSession(trackingTransport, second));
        REQUIRE(waitFor(freshRt, [&] {
            return elementText(freshRt, "home-ether-status") == "Ether: loaded(1)";
        }));
        CHECK(elementText(freshRt, "home-ether-0-0") == "New Published");
        CHECK_FALSE(anyElementTextContains(freshRt.snapshot(0, 0), "Old Published"));
    }
}

TEST_CASE("m4 scope change cancels pending Detail and clears stale Detail tracking") {
    FixtureServer server;
    server.homeBody = homeWithTitle("content-d", "Detail Movie");
    std::mutex gateMutex;
    std::condition_variable gateCv;
    bool releaseDetail = false;
    std::atomic<bool> startedDetail{false};
    std::atomic<int> detailCalls{0};
    server.onDetail = [&](const httplib::Request&, httplib::Response& res) {
        const int call = detailCalls.fetch_add(1) + 1;
        if (call == 1) {
            startedDetail.store(true);
            std::unique_lock<std::mutex> lock(gateMutex);
            gateCv.wait_for(lock, 5s, [&] { return releaseDetail; });
            res.set_content(detailWithEditions("content-d", "Old Detail Title", {{"8001", "2160p"}}),
                            "application/json");
            return;
        }
        res.set_content(detailWithEditions("content-d", "Fresh Detail Title", {{"8001", "2160p"}}),
                        "application/json");
    };
    server.onHome = [&](const httplib::Request& req, httplib::Response& res) {
        if (req.get_header_value("X-Profile-Id") == "profile-b")
            res.set_content(homeWithTitle("content-b", "Profile B Home"), "application/json");
        else
            res.set_content(homeWithTitle("content-d", "Detail Movie"), "application/json");
    };
    REQUIRE(server.start());
    auto transport = [&](const ether::HttpRequest& request) {
        return ether::perform(request, ether::HttpLimits{}, std::stop_token{});
    };

    platform::ShellRuntime rt(ui::FrameTime{});
    rt.setEtherSession(ether::EtherSession(transport, settingsFor(server.baseUrl(), "profile-a")));
    REQUIRE(waitFor(rt, [&] {
        return elementText(rt, "home-ether-status") == "Ether: loaded(1)";
    }));
    REQUIRE(rt.focusedId() == "home-ether-0-0");
    press(rt, ui::RemoteKey::Enter);
    REQUIRE(rt.route() == "detail");
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (!startedDetail.load() && std::chrono::steady_clock::now() < deadline) {
        rt.step(ui::FrameTime{});
        std::this_thread::sleep_for(5ms);
    }
    REQUIRE(startedDetail.load());

    // Switch profile while the Detail request is in flight: the old scope's
    // Detail is cleared and the screen leaves the stale item.
    rt.setEtherSession(ether::EtherSession(transport, settingsFor(server.baseUrl(), "profile-b")));
    CHECK(rt.route() == "home");
    CHECK_FALSE(anyElementTextContains(rt.snapshot(0, 0), "Detail Movie"));
    CHECK_FALSE(catalogueState(rt).contains("detail"));
    {
        std::lock_guard<std::mutex> lock(gateMutex);
        releaseDetail = true;
    }
    gateCv.notify_all();
    REQUIRE(waitFor(rt, [&] {
        return elementText(rt, "home-ether-status") == "Ether: loaded(1)";
    }));
    CHECK(elementText(rt, "home-ether-0-0") == "Profile B Home");
    for (int i = 0; i < 10; ++i) {
        rt.step(ui::FrameTime{});
        std::this_thread::sleep_for(2ms);
    }
    CHECK_FALSE(anyElementTextContains(rt.snapshot(0, 0), "Old Detail Title"));
    {
        std::lock_guard<std::mutex> lock(server.mutex);
        CHECK(server.detailHits == 1);
    }
}

TEST_CASE("m4 Back cancels pending Detail and a late result cannot land") {
    FixtureServer server;
    server.homeBody = homeWithTitle("content-back", "Back Movie");
    std::mutex gateMutex;
    std::condition_variable gateCv;
    bool releaseDetail = false;
    std::atomic<bool> startedDetail{false};
    std::atomic<bool> sawCancel{false};
    std::atomic<int> detailCalls{0};
    server.onDetail = [&](const httplib::Request&, httplib::Response& res) {
        const int call = detailCalls.fetch_add(1) + 1;
        if (call == 1) {
            startedDetail.store(true);
            std::unique_lock<std::mutex> lock(gateMutex);
            gateCv.wait_for(lock, 5s, [&] { return releaseDetail; });
            res.set_content(detailWithEditions("content-back", "Old Back Detail", {{"8101", "1080p"}}),
                            "application/json");
            return;
        }
        res.set_content(detailWithEditions("content-back", "Fresh Back Detail", {{"8101", "1080p"}}),
                        "application/json");
    };
    REQUIRE(server.start());
    auto transport = [&](const ether::HttpRequest& request) {
        const ether::HttpResponse response =
            ether::perform(request, ether::HttpLimits{}, std::stop_token{});
        if (request.url.find("/api/v2/catalog/items/") != std::string::npos &&
            request.identity.bearerToken == "FIXTURE-TOKEN-abc")
            sawCancel.store(request.cancel.stop_requested());
        return response;
    };

    platform::ShellRuntime rt(ui::FrameTime{});
    rt.setEtherSession(ether::EtherSession(transport, settingsFor(server.baseUrl(), "profile-a")));
    REQUIRE(waitFor(rt, [&] {
        return elementText(rt, "home-ether-status") == "Ether: loaded(1)";
    }));
    REQUIRE(rt.focusedId() == "home-ether-0-0");
    press(rt, ui::RemoteKey::Enter);
    REQUIRE(rt.route() == "detail");
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (!startedDetail.load() && std::chrono::steady_clock::now() < deadline) {
        rt.step(ui::FrameTime{});
        std::this_thread::sleep_for(5ms);
    }
    REQUIRE(startedDetail.load());

    press(rt, ui::RemoteKey::Back);
    CHECK(rt.route() == "home");
    {
        std::lock_guard<std::mutex> lock(gateMutex);
        releaseDetail = true;
    }
    gateCv.notify_all();
    for (int i = 0; i < 20; ++i) {
        rt.step(ui::FrameTime{});
        std::this_thread::sleep_for(5ms);
    }
    CHECK(sawCancel.load());
    CHECK_FALSE(anyElementTextContains(rt.snapshot(0, 0), "Old Back Detail"));
    CHECK_FALSE(catalogueState(rt).contains("detail"));

    // Reopening Detail gets a fresh request id and the old late result cannot
    // satisfy it.
    press(rt, ui::RemoteKey::Enter);
    REQUIRE(rt.route() == "detail");
    REQUIRE(waitFor(rt, [&] {
        return elementText(rt, "detail-title") == "Fresh Back Detail" &&
               elementText(rt, etherRowId("content-back", "8101")).find("1080p") !=
                   std::string::npos;
    }));
    CHECK(detailCalls.load() == 2);
}

namespace {

std::string directPlayCaps(int revision = 1) {
    return json{{"revision", "ether-playback-v3"},
                {"state", "available"},
                {"allowed", true},
                {"installation_id", "install-1"},
                {"protocol_versions", {3}},
                {"features", {"ether_direct_delivery_only_v1", "ether_direct_play_grants_v1"}},
                {"deliveries", {"original_http"}},
                {"direct_play_grants", {{"revision", revision}}}}
        .dump();
}

std::string legacyDirectCaps() {
    return json{{"revision", "ether-playback-v3"},
                {"state", "available"},
                {"allowed", true},
                {"installation_id", "install-1"},
                {"protocol_versions", {3}},
                {"features", {"ether_direct_delivery_only_v1"}},
                {"deliveries", {"original_http"}}}
        .dump();
}

json directPlayGrantJson(const std::string& itemId, const std::string& fileIdEdition,
                         const std::string& editionId, const std::string& repId,
                         const std::string& mediaUrl, const std::string& grantId = "g_1",
                         const std::string& handle = "rh_9f3c1A7b5D2e4F6a8B0c") {
    (void)fileIdEdition;
    return json{{"revision", 1},
                {"grant_id", grantId},
                {"kind", "direct_original"},
                {"selection", "explicit"},
                {"item_id", itemId},
                {"edition_id", editionId},
                {"representation_id", repId},
                {"byte_length", int64_t{19044761600LL}},
                {"strong_etag", "\"ed-etag-1\""},
                {"content_encoding", "identity"},
                {"media_url", mediaUrl},
                {"expires_at", "2026-12-15T20:15:00Z"},
                {"server_time", "2026-12-15T20:00:00Z"},
                {"renewal_handle", handle}};
}

struct WatchedRequests {
    std::mutex m;
    std::vector<std::string> lines;
    void install(FixtureServer& server) {
        server.srv.set_logger([this](const httplib::Request& req, const httplib::Response&) {
            std::lock_guard<std::mutex> lock(m);
            lines.push_back(req.method + " " + req.path);
        });
    }
    bool sawManaged() {
        std::lock_guard<std::mutex> lock(m);
        for (const std::string& line : lines) {
            if (line.find("/api/v2/playback/start") != std::string::npos ||
                line.find("/api/v2/playback/stop") != std::string::npos ||
                line.find("/api/v2/stream/") != std::string::npos ||
                line.find("/progress") != std::string::npos ||
                line.find("/cleanup") != std::string::npos)
                return true;
        }
        return false;
    }
    int grants() {
        std::lock_guard<std::mutex> lock(m);
        int n = 0;
        for (const std::string& line : lines)
            if (line.find("/api/v2/direct-play/grants") != std::string::npos) ++n;
        return n;
    }
};

} // namespace

TEST_CASE("direct-play UI: legacy capability keeps Ether catalogue-only") {
    FixtureServer server;
    server.homeBody = homeWithTitle("content-legacy", "Legacy Movie");
    server.detailBody = detailWithEditions("content-legacy", "Legacy Movie", {{"9001", "2160p"}});
    std::atomic<int> grants{0};
    server.srv.Get("/api/v2/playback/capabilities", [&](const httplib::Request&,
                                                        httplib::Response& res) {
        res.set_content(legacyDirectCaps(), "application/json");
    });
    server.srv.Post("/api/v2/direct-play/grants", [&](const httplib::Request&,
                                                      httplib::Response& res) {
        grants.fetch_add(1);
        res.status = 500;
    });
    REQUIRE(server.start());
    platform::ShellRuntime rt(ui::FrameTime{});
    rt.setEtherSession(sessionFor(server, "profile-a"));
    REQUIRE(waitFor(rt, [&] {
        return elementText(rt, "home-ether-status") == "Ether: loaded(1)";
    }));
    REQUIRE(rt.focusedId() == "home-ether-0-0");
    press(rt, ui::RemoteKey::Enter);
    REQUIRE(rt.route() == "detail");
    REQUIRE(waitFor(rt, [&] {
        return elementText(rt, etherRowId("content-legacy", "9001")).find("2160p") !=
               std::string::npos;
    }));
    const std::string row = elementText(rt, etherRowId("content-legacy", "9001"));
    CHECK(row.find("Metadata only") != std::string::npos);
    CHECK(row.find(ether::kCataloguePlayReasonCode) != std::string::npos);
    CHECK(ui::findElement(rt.root(), "detail-play") == nullptr);
    const ui::Element* versionRow =
        ui::findElement(rt.root(), etherRowId("content-legacy", "9001"));
    REQUIRE(versionRow != nullptr);
    CHECK_FALSE(versionRow->focusable);
    CHECK_FALSE(rt.takePendingOpen().has_value());
    CHECK(grants.load() == 0);
    const json snapshot = json::parse(rt.snapshot(0, 0).player);
    CHECK(snapshot["catalogue"]["capabilities"]["directPlaySupported"] == false);
}

TEST_CASE("direct-play UI: concrete Ether version grants, pending, exact pinned retry and typed refusal") {
    FixtureServer server;
    const std::string itemId = "content-direct";
    const std::string mediaUrl =
        "https://media.example/signed-resource?sig=MEDIA-SIG-SECRET";
    server.homeBody = homeWithTitle(itemId, "Direct Movie");
    server.detailBody = detailWithEditions(itemId, "Direct Movie", {{"9001", "2160p"}});
    WatchedRequests watched;
    watched.install(server);
    server.srv.Get("/api/v2/playback/capabilities", [&](const httplib::Request&,
                                                        httplib::Response& res) {
        res.set_content(directPlayCaps(), "application/json");
    });
    std::mutex grantMutex;
    std::condition_variable grantCv;
    bool holdGrant = true;
    bool releaseGrant = false;
    bool grantStarted = false;
    std::vector<json> grantBodies;
    std::vector<std::string> grantAuth;
    std::vector<std::string> grantProfiles;
    std::vector<std::string> grantContentTypes;
    bool refuseGrant = false;
    server.srv.Post("/api/v2/direct-play/grants", [&](const httplib::Request& req,
                                                      httplib::Response& res) {
        {
            std::unique_lock<std::mutex> lock(grantMutex);
            grantBodies.push_back(json::parse(req.body));
            grantAuth.push_back(req.get_header_value("Authorization"));
            grantProfiles.push_back(req.get_header_value("X-Profile-Id"));
            grantContentTypes.push_back(req.get_header_value("Content-Type"));
            grantStarted = true;
            grantCv.notify_all();
            if (holdGrant) grantCv.wait_for(lock, 5s, [&] { return releaseGrant; });
            if (refuseGrant) {
                res.status = 409;
                res.set_content(
                    json{{"type", "/problems/direct_play/edition_changed"},
                         {"title", "Direct play unavailable"},
                         {"status", 409},
                         {"reason", "EDITION_CHANGED"},
                         {"retryable", false},
                         {"detail", "upstream https://provider.example/x?sig=LEAK-SECRET"}}
                        .dump(),
                    "application/problem+json");
                return;
            }
        }
        res.status = 201;
        res.set_content(directPlayGrantJson(itemId, "9001", "ed-1", "rep-1", mediaUrl).dump(),
                        "application/json");
    });
    REQUIRE(server.start());

    platform::ShellRuntime rt(ui::FrameTime{});
    rt.setEtherSession(sessionFor(server, "profile-a"));
    REQUIRE(waitFor(rt, [&] {
        return elementText(rt, "home-ether-status") == "Ether: loaded(1)";
    }));
    REQUIRE(rt.focusedId() == "home-ether-0-0");
    press(rt, ui::RemoteKey::Enter);
    REQUIRE(rt.route() == "detail");
    REQUIRE(waitFor(rt, [&] {
        return elementText(rt, etherRowId("content-direct", "9001")).find("2160p") !=
                   std::string::npos &&
               ui::findElement(rt.root(), "detail-play") != nullptr;
    }));
    const std::string row = elementText(rt, etherRowId("content-direct", "9001"));
    CHECK(row.find("Metadata only") == std::string::npos);
    CHECK(row.find(ether::kCataloguePlayReasonCode) == std::string::npos);
    const ui::Element* versionRow =
        ui::findElement(rt.root(), etherRowId("content-direct", "9001"));
    REQUIRE(versionRow != nullptr);
    CHECK(versionRow->focusable);
    REQUIRE(rt.focusedId() == "detail-play");

    // Play resolves a grant off-frame and shows pending honestly.
    press(rt, ui::RemoteKey::Enter);
    {
        std::unique_lock<std::mutex> lock(grantMutex);
        REQUIRE(grantCv.wait_for(lock, 3s, [&] { return grantStarted; }));
        REQUIRE(grantBodies.size() == 1);
        CHECK(grantBodies[0]["selection"] == "explicit");
        CHECK(grantBodies[0]["item_id"] == itemId);
        CHECK(grantBodies[0]["file_id"] == "9001");
        CHECK(!grantBodies[0].contains("edition_id"));
        CHECK(grantAuth[0] == "Bearer FIXTURE-TOKEN-abc");
        CHECK(grantProfiles[0] == "profile-a");
        CHECK(grantContentTypes[0].find("application/json") != std::string::npos);
    }
    rt.step(ui::FrameTime{});
    CHECK(elementText(rt, "detail-status").find("Resolving Ether direct play") != std::string::npos);
    CHECK(rt.snapshot(0, 0).route == "detail");
    CHECK_FALSE(rt.takePendingOpen().has_value());
    const json pendingPlayer = json::parse(rt.snapshot(0, 0).player);
    CHECK(pendingPlayer["catalogue"]["directPlay"]["state"] == "pending");

    {
        std::lock_guard<std::mutex> lock(grantMutex);
        releaseGrant = true;
    }
    grantCv.notify_all();
    std::optional<media::MediaSource> opened;
    REQUIRE(waitFor(rt, [&] {
        rt.step(ui::FrameTime{});
        if (auto candidate = rt.takePendingOpen()) {
            opened = candidate;
            return true;
        }
        return false;
    }));
    REQUIRE(opened.has_value());
    CHECK(opened->uri == mediaUrl);
    REQUIRE(opened->directPlay.has_value());
    CHECK(opened->directPlay->pinned());
    CHECK(opened->directPlay->editionId == "ed-1");
    CHECK(opened->directPlay->representationId == "rep-1");
    CHECK(opened->sourceId == opened->directPlay->identityKey());
    CHECK(opened->sourceId.find("http") == std::string::npos);
    CHECK(opened->sourceId.find("ed-etag") == std::string::npos);
    const std::string snapshotText = rt.snapshot(0, 0).player;
    CHECK(snapshotText.find("MEDIA-SIG-SECRET") == std::string::npos);
    CHECK(snapshotText.find("LEAK-SECRET") == std::string::npos);
    CHECK(snapshotText.find("rh_9f3c1A7b5D2e4F6a8B0c") == std::string::npos);
    CHECK(snapshotText.find("FIXTURE-TOKEN") == std::string::npos);
    CHECK(snapshotText.find("ed-etag-1") == std::string::npos);

    // Exact Retry/Resume: next Play uses the pinned selector (edition /
    // representation / byte_length / strong_etag), never file_id.
    {
        std::lock_guard<std::mutex> lock(grantMutex);
        holdGrant = false;
    }
    REQUIRE(rt.focusedId() == "detail-play");
    press(rt, ui::RemoteKey::Enter);
    std::optional<media::MediaSource> second;
    REQUIRE(waitFor(rt, [&] {
        rt.step(ui::FrameTime{});
        if (auto candidate = rt.takePendingOpen()) {
            second = candidate;
            return true;
        }
        return false;
    }));
    REQUIRE(second.has_value());
    {
        std::lock_guard<std::mutex> lock(grantMutex);
        REQUIRE(grantBodies.size() == 2);
        const json& body = grantBodies[1];
        CHECK(body["selection"] == "explicit");
        CHECK(body["item_id"] == itemId);
        CHECK(body["edition_id"] == "ed-1");
        CHECK(body["representation_id"] == "rep-1");
        CHECK(body["byte_length"] == int64_t{19044761600LL});
        CHECK(body["strong_etag"] == "\"ed-etag-1\"");
        CHECK(!body.contains("file_id"));
    }

    // Refusal keeps the screen honest: named typed reason, no pending open.
    {
        std::lock_guard<std::mutex> lock(grantMutex);
        refuseGrant = true;
    }
    REQUIRE(rt.focusedId() == "detail-play");
    press(rt, ui::RemoteKey::Enter);
    REQUIRE(waitFor(rt, [&] {
        return elementText(rt, "detail-status").find("EDITION_CHANGED") != std::string::npos;
    }));
    CHECK_FALSE(rt.takePendingOpen().has_value());
    const std::string refusalText = elementText(rt, "detail-status");
    CHECK(refusalText.find("Direct play unavailable: EDITION_CHANGED") != std::string::npos);
    CHECK(refusalText.find("LEAK-SECRET") == std::string::npos);
    const json refusedPlayer = json::parse(rt.snapshot(0, 0).player);
    CHECK(refusedPlayer["catalogue"]["directPlay"]["state"] == "refused");
    CHECK(refusedPlayer["catalogue"]["directPlay"]["reasonCode"] == "EDITION_CHANGED");
    CHECK_FALSE(watched.sawManaged());
    CHECK(watched.grants() >= 3); // explicit + exact pinned + refused exact pinned (no renew)
}

TEST_CASE("direct-play UI: Auto/placeholder offers are rejected as explicit editions") {
    FixtureServer server;
    server.homeBody = homeWithTitle("content-auto", "Placeholder Movie");
    server.detailBody =
        detailWithEditions("content-auto", "Placeholder Movie", {{"auto", "2160p"},
                                                                  {"placeholder", "1080p"}});
    WatchedRequests watched;
    watched.install(server);
    server.srv.Get("/api/v2/playback/capabilities", [&](const httplib::Request&,
                                                        httplib::Response& res) {
        res.set_content(directPlayCaps(), "application/json");
    });
    server.srv.Post("/api/v2/direct-play/grants", [&](const httplib::Request&,
                                                      httplib::Response& res) {
        res.status = 500;
    });
    REQUIRE(server.start());
    platform::ShellRuntime rt(ui::FrameTime{});
    rt.setEtherSession(sessionFor(server, "profile-a"));
    REQUIRE(waitFor(rt, [&] {
        return elementText(rt, "home-ether-status") == "Ether: loaded(1)";
    }));
    REQUIRE(rt.focusedId() == "home-ether-0-0");
    press(rt, ui::RemoteKey::Enter);
    REQUIRE(rt.route() == "detail");
    REQUIRE(waitFor(rt, [&] {
        return (elementText(rt, etherRowId("content-auto", "auto")).find("2160p") !=
                    std::string::npos) &&
               elementText(rt, etherRowId("content-auto", "placeholder")).find("1080p") !=
                   std::string::npos;
    }));
    CHECK(elementText(rt, etherRowId("content-auto", "auto"))
              .find("ether_auto_placeholder_rejected") != std::string::npos);
    CHECK(elementText(rt, etherRowId("content-auto", "placeholder"))
              .find("ether_auto_placeholder_rejected") != std::string::npos);
    CHECK(ui::findElement(rt.root(), "detail-play") == nullptr);
    for (const std::string& id :
         {etherRowId("content-auto", "auto"), etherRowId("content-auto", "placeholder")}) {
        const ui::Element* row = ui::findElement(rt.root(), id);
        REQUIRE(row != nullptr);
        CHECK_FALSE(row->focusable);
    }
    CHECK_FALSE(rt.takePendingOpen().has_value());
    CHECK(watched.grants() == 0);
}

TEST_CASE("direct-play UI: profile switch cancels an in-flight grant and drops its late answer") {
    FixtureServer server;
    const std::string itemId = "content-cancel";
    server.homeBody = homeWithTitle(itemId, "Cancel Movie");
    server.detailBody = detailWithEditions(itemId, "Cancel Movie", {{"9001", "2160p"}});
    std::mutex grantMutex;
    std::condition_variable grantCv;
    bool releaseGrant = false;
    bool grantStarted = false;
    server.srv.Get("/api/v2/playback/capabilities", [&](const httplib::Request& req,
                                                        httplib::Response& res) {
        res.set_content(req.get_header_value("X-Profile-Id") == "profile-a" ? directPlayCaps()
                                                                              : directPlayCaps(),
                        "application/json");
    });
    server.srv.Post("/api/v2/direct-play/grants", [&](const httplib::Request&,
                                                      httplib::Response& res) {
        {
            std::unique_lock<std::mutex> lock(grantMutex);
            grantStarted = true;
            grantCv.notify_all();
            grantCv.wait_for(lock, 5s, [&] { return releaseGrant; });
        }
        res.status = 201;
        res.set_content(directPlayGrantJson(itemId, "9001", "ed-1", "rep-1",
                                            "https://media.example/old?sig=OLD-SECRET")
                            .dump(),
                        "application/json");
    });
    REQUIRE(server.start());
    platform::ShellRuntime rt(ui::FrameTime{});
    rt.setEtherSession(sessionFor(server, "profile-a"));
    REQUIRE(waitFor(rt, [&] {
        return elementText(rt, "home-ether-status") == "Ether: loaded(1)";
    }));
    press(rt, ui::RemoteKey::Enter);
    REQUIRE(rt.route() == "detail");
    REQUIRE(waitFor(rt, [&] {
        return ui::findElement(rt.root(), "detail-play") != nullptr;
    }));
    press(rt, ui::RemoteKey::Enter);
    {
        std::unique_lock<std::mutex> lock(grantMutex);
        REQUIRE(grantCv.wait_for(lock, 3s, [&] { return grantStarted; }));
    }
    // Profile/scope change cancels the pending grant and leaves Detail.
    rt.setEtherSession(sessionFor(server, "profile-b"));
    {
        std::lock_guard<std::mutex> lock(grantMutex);
        releaseGrant = true;
    }
    grantCv.notify_all();
    for (int i = 0; i < 50; ++i) {
        rt.step(ui::FrameTime{});
        if (rt.route() == "home" && !rt.takePendingOpen().has_value()) {
            const json player = json::parse(rt.snapshot(0, 0).player, nullptr, false);
            if (player.is_object()) {
                bool pending = false;
                const auto cat = player.find("catalogue");
                if (cat != player.end() && cat->is_object()) {
                    const auto dp = cat->find("directPlay");
                    if (dp != cat->end() && dp->is_object())
                        pending = dp->contains("requestId") && dp->value("state", "") == "pending";
                }
                CHECK_FALSE(pending);
            }
        }
        std::this_thread::sleep_for(2ms);
    }
    CHECK(rt.route() == "home");
    CHECK_FALSE(rt.takePendingOpen().has_value());
    CHECK(rt.snapshot(0, 0).player.find("OLD-SECRET") == std::string::npos);
}

TEST_CASE("direct-play UI: durable pinned selector survives restart and never crosses scope") {
    FixtureServer server;
    const std::string itemId = "content-persist";
    const std::string mediaUrl =
        "https://media.example/persisted-resource?sig=PERSIST-SECRET";
    server.homeBody = homeWithTitle(itemId, "Persisted Movie");
    server.detailBody = detailWithEditions(itemId, "Persisted Movie", {{"9001", "2160p"}});
    server.srv.Get("/api/v2/playback/capabilities", [&](const httplib::Request&,
                                                        httplib::Response& res) {
        res.set_content(directPlayCaps(), "application/json");
    });
    std::mutex bodyMutex;
    std::vector<json> bodies;
    server.srv.Post("/api/v2/direct-play/grants", [&](const httplib::Request& req,
                                                      httplib::Response& res) {
        {
            std::lock_guard<std::mutex> lock(bodyMutex);
            bodies.push_back(json::parse(req.body));
        }
        res.status = 201;
        res.set_content(directPlayGrantJson(itemId, "9001", "ed-pin", "rep-pin", mediaUrl).dump(),
                        "application/json");
    });
    REQUIRE(server.start());

    // First process: resolve a grant and persist ONLY its private selector.
    std::vector<media::DirectPlayPin> savedPins;
    {
        platform::ShellRuntime rt(ui::FrameTime{});
        rt.setDirectPlayPinSink([&](const media::DirectPlayPin& pin) {
            savedPins.push_back(pin);
        });
        rt.setEtherSession(sessionFor(server, "profile-a"));
        REQUIRE(waitFor(rt, [&] {
            return elementText(rt, "home-ether-status") == "Ether: loaded(1)";
        }));
        press(rt, ui::RemoteKey::Enter);
        REQUIRE(rt.route() == "detail");
        REQUIRE(waitFor(rt, [&] {
            return ui::findElement(rt.root(), "detail-play") != nullptr;
        }));
        press(rt, ui::RemoteKey::Enter);
        REQUIRE(waitFor(rt, [&] { return rt.takePendingOpen().has_value(); }));
        REQUIRE(savedPins.size() == 1);
    }
    const media::DirectPlayPin pin = savedPins[0];
    REQUIRE(pin.pinned());
    CHECK(pin.scopeKey == "ether|server-fixture|account-fixture|profile-a");
    CHECK(pin.itemId == itemId);
    CHECK(pin.editionId == "ed-pin");
    CHECK(pin.representationId == "rep-pin");
    CHECK(pin.byteLength == int64_t{19044761600LL});
    CHECK(pin.strongEtag == "\"ed-etag-1\"");
    CHECK(pin.contentEncoding == "identity");
    CHECK(pin.title == "Persisted Movie");
    CHECK(pin.identityKey() ==
          "ether-direct|ether|server-fixture|account-fixture|profile-a|content-persist|ed-pin|rep-pin");

    // Simulated restart: a fresh runtime gets the committed sidecar pins and a
    // library checkpoint under the stable scope|item|edition|representation id.
    auto library = std::make_shared<media::LibraryStore>();
    std::string loadError;
    REQUIRE(library->load("/nonexistent/silo-library.json", loadError));
    library->recordProgress(pin.identityKey(), "Persisted Movie", "ether:item:ed:rep",
                            media::IdentityStrength::Verified, 50'000'000'000LL,
                            100'000'000'000LL, 1000);
    platform::ShellRuntime restarted(ui::FrameTime{});
    restarted.setDirectPlayPins({pin});
    restarted.setEtherSession(sessionFor(server, "profile-a"));
    REQUIRE(waitFor(restarted, [&] {
        return elementText(restarted, "home-ether-status") == "Ether: loaded(1)";
    }));
    press(restarted, ui::RemoteKey::Enter);
    REQUIRE(restarted.route() == "detail");
    // The committed library snapshot arrives after the catalogue Detail opened;
    // reconciliation rebuilds Detail with the pinned Resume.
    restarted.setLibrary(library);
    REQUIRE(waitFor(restarted, [&] {
        return ui::findElement(restarted.root(), "detail-play") != nullptr &&
               elementText(restarted, "detail-resume").find("Resume from") != std::string::npos;
    }));
    CHECK(elementText(restarted, "detail-play").find("Resume") != std::string::npos);
    press(restarted, ui::RemoteKey::Enter);
    REQUIRE(waitFor(restarted, [&] { return restarted.takePendingOpen().has_value(); }));
    {
        std::lock_guard<std::mutex> lock(bodyMutex);
        REQUIRE(bodies.size() == 2);
        const json& exact = bodies.back();
        CHECK(exact["selection"] == "explicit");
        CHECK(exact["item_id"] == itemId);
        CHECK(exact["edition_id"] == "ed-pin");
        CHECK(exact["representation_id"] == "rep-pin");
        CHECK(exact["byte_length"] == int64_t{19044761600LL});
        CHECK(exact["strong_etag"] == "\"ed-etag-1\"");
        CHECK(!exact.contains("file_id"));
        CHECK(!exact.contains("media_url"));
        CHECK(!exact.contains("renewal_handle"));
        CHECK(!exact.contains("grant_id"));
    }
    CHECK(restarted.snapshot(0, 0).player.find("PERSIST-SECRET") == std::string::npos);
    CHECK(restarted.snapshot(0, 0).player.find("ed-etag-1") == std::string::npos);
    CHECK(restarted.snapshot(0, 0).player.find("rh_9f3c1A7b5D2e4F6a8B0c") == std::string::npos);

    // Another profile never inherits the profile-a pin: it issues the ordinary
    // explicit file offer, not the pinned selector.
    platform::ShellRuntime otherProfile(ui::FrameTime{});
    otherProfile.setDirectPlayPins({pin});
    otherProfile.setEtherSession(sessionFor(server, "profile-b"));
    REQUIRE(waitFor(otherProfile, [&] {
        return elementText(otherProfile, "home-ether-status") == "Ether: loaded(1)";
    }));
    press(otherProfile, ui::RemoteKey::Enter);
    REQUIRE(otherProfile.route() == "detail");
    REQUIRE(waitFor(otherProfile, [&] {
        return ui::findElement(otherProfile.root(), "detail-play") != nullptr;
    }));
    press(otherProfile, ui::RemoteKey::Enter);
    REQUIRE(waitFor(otherProfile, [&] {
        return otherProfile.takePendingOpen().has_value();
    }));
    {
        std::lock_guard<std::mutex> lock(bodyMutex);
        REQUIRE(bodies.size() == 3);
        const json& offer = bodies.back();
        CHECK(offer["selection"] == "explicit");
        CHECK(offer["file_id"] == "9001");
        CHECK(!offer.contains("edition_id"));
        CHECK(!offer.contains("strong_etag"));
    }

    // Missing pinned entry for existing Ether progress: fail closed to the
    // catalogue-only versions list; no primary action substitutes an edition.
    platform::ShellRuntime missingPin(ui::FrameTime{});
    missingPin.setEtherSession(sessionFor(server, "profile-a"));
    REQUIRE(waitFor(missingPin, [&] {
        return elementText(missingPin, "home-ether-status") == "Ether: loaded(1)";
    }));
    press(missingPin, ui::RemoteKey::Enter);
    REQUIRE(missingPin.route() == "detail");
    REQUIRE(waitFor(missingPin, [&] {
        return elementText(missingPin, etherRowId("content-persist", "9001")).find("2160p") !=
               std::string::npos;
    }));
    missingPin.setLibrary(library);
    CHECK(ui::findElement(missingPin.root(), "detail-play") == nullptr);
    CHECK(elementText(missingPin, "detail-resume") == "Pinned version unavailable");
    const ui::Element* versionRow =
        ui::findElement(missingPin.root(), etherRowId("content-persist", "9001"));
    REQUIRE(versionRow != nullptr);
    CHECK(versionRow->focusable);
}

TEST_CASE("direct-play UI: Auto is an explicit row only for multiple playable versions") {
    FixtureServer server;
    const std::string itemId = "content-auto-row";
    server.homeBody = homeWithTitle(itemId, "Auto Movie");
    server.detailBody = detailWithEditions(
        itemId, "Auto Movie", {{"9001", "2160p"}, {"9002", "1080p"}});
    WatchedRequests watched;
    watched.install(server);
    server.srv.Get("/api/v2/playback/capabilities", [&](const httplib::Request&,
                                                        httplib::Response& res) {
        res.set_content(directPlayCaps(), "application/json");
    });
    std::mutex bodyMutex;
    std::vector<json> bodies;
    server.srv.Post("/api/v2/direct-play/grants", [&](const httplib::Request& req,
                                                      httplib::Response& res) {
        json body = json::parse(req.body);
        {
            std::lock_guard<std::mutex> lock(bodyMutex);
            bodies.push_back(body);
        }
        json grant = directPlayGrantJson(itemId, "9001", "ed-auto", "rep-auto",
                                         "https://media.example/auto?sig=AUTO-SECRET");
        if (body.value("selection", "") == "auto") grant["selection"] = "auto";
        res.status = 201;
        res.set_content(grant.dump(), "application/json");
    });
    REQUIRE(server.start());
    platform::ShellRuntime rt(ui::FrameTime{});
    rt.setEtherSession(sessionFor(server, "profile-a"));
    REQUIRE(waitFor(rt, [&] {
        return elementText(rt, "home-ether-status") == "Ether: loaded(1)";
    }));
    press(rt, ui::RemoteKey::Enter);
    REQUIRE(rt.route() == "detail");
    REQUIRE(waitFor(rt, [&] {
        return elementText(rt, autoRowId()).find("Auto") != std::string::npos;
    }));
    // Explicit rows remain exact and available; Auto is its own row.
    CHECK(elementText(rt, etherRowId("content-auto-row", "9001")).find("2160p") !=
          std::string::npos);
    CHECK(elementText(rt, etherRowId("content-auto-row", "9002")).find("1080p") !=
          std::string::npos);
    const ui::Element* autoRow = ui::findElement(rt.root(), autoRowId());
    REQUIRE(autoRow != nullptr);
    CHECK(autoRow->focusable);

    // Selecting the Auto row issues the explicit selection:"auto" request once.
    REQUIRE(rt.focusedId() == "detail-play");
    press(rt, ui::RemoteKey::Down); // version-row-0
    press(rt, ui::RemoteKey::Down); // version-row-1
    press(rt, ui::RemoteKey::Down); // version-row-2 (Auto)
    REQUIRE(rt.focusedId() == autoRowId());
    press(rt, ui::RemoteKey::Enter);
    REQUIRE(waitFor(rt, [&] { return rt.takePendingOpen().has_value(); }));
    {
        std::lock_guard<std::mutex> lock(bodyMutex);
        REQUIRE(bodies.size() == 1);
        CHECK(bodies[0]["selection"] == "auto");
        CHECK(bodies[0]["item_id"] == itemId);
        CHECK(!bodies[0].contains("file_id"));
        CHECK(!bodies[0].contains("edition_id"));
    }
    // Selecting the Auto row again with an existing Auto pin is an exact pinned
    // retry, never a second Auto resolution that could substitute an edition.
    REQUIRE(rt.focusedId() == autoRowId());
    press(rt, ui::RemoteKey::Enter);
    REQUIRE(waitFor(rt, [&] { return rt.takePendingOpen().has_value(); }));
    {
        std::lock_guard<std::mutex> lock(bodyMutex);
        REQUIRE(bodies.size() == 2);
        CHECK(bodies[1]["selection"] == "explicit");
        CHECK(bodies[1]["edition_id"] == "ed-auto");
        CHECK(bodies[1]["representation_id"] == "rep-auto");
        CHECK(!bodies[1].contains("file_id"));
    }
    // A concrete explicit row still issues its exact file offer (deliberate new
    // selection, never an Auto call).
    press(rt, ui::RemoteKey::Up); // version-row-1
    press(rt, ui::RemoteKey::Up); // version-row-0
    REQUIRE(rt.focusedId() == etherRowId("content-auto-row", "9001"));
    press(rt, ui::RemoteKey::Enter);
    REQUIRE(waitFor(rt, [&] { return rt.takePendingOpen().has_value(); }));
    {
        std::lock_guard<std::mutex> lock(bodyMutex);
        REQUIRE(bodies.size() == 3);
        CHECK(bodies[2]["selection"] == "explicit");
        CHECK(bodies[2]["file_id"] == "9001");
        CHECK(!bodies[2].contains("edition_id"));
    }
    CHECK_FALSE(watched.sawManaged());
}

TEST_CASE("direct-play UI: live renewal result reaches the callback sink and updates the durable pin") {
    FixtureServer server;
    const std::string itemId = "content-renew";
    const std::string oldUrl =
        "https://media.example/old-resource?sig=OLD-RENEW-SECRET";
    const std::string newUrl =
        "https://media.example/new-resource?sig=NEW-RENEW-SECRET";
    server.homeBody = homeWithTitle(itemId, "Renew Movie");
    server.detailBody = detailWithEditions(itemId, "Renew Movie", {{"9001", "2160p"}});
    WatchedRequests watched;
    watched.install(server);
    server.srv.Get("/api/v2/playback/capabilities", [&](const httplib::Request&,
                                                        httplib::Response& res) {
        res.set_content(directPlayCaps(), "application/json");
    });
    std::mutex m;
    std::vector<json> renewBodies;
    bool refuseRenew = false;
    server.srv.Post("/api/v2/direct-play/grants", [&](const httplib::Request&,
                                                      httplib::Response& res) {
        res.status = 201;
        res.set_content(directPlayGrantJson(itemId, "9001", "ed-r", "rep-r", oldUrl).dump(),
                        "application/json");
    });
    server.srv.Post("/api/v2/direct-play/grants/renew", [&](const httplib::Request& req,
                                                            httplib::Response& res) {
        {
            std::lock_guard<std::mutex> lock(m);
            renewBodies.push_back(json::parse(req.body));
        }
        if (refuseRenew) {
            res.status = 412;
            res.set_content(
                json{{"type", "/problems/direct_play/validator_changed"},
                     {"title", "Direct play unavailable"},
                     {"status", 412},
                     {"reason", "VALIDATOR_CHANGED"},
                     {"retryable", false},
                     {"detail", "upstream https://leak.example/?sig=RENEW-LEAK"}}
                    .dump(),
                "application/problem+json");
            return;
        }
        json rotated = directPlayGrantJson(itemId, "9001", "ed-r", "rep-r", newUrl,
                                           "g_2", "rh_7b2d9E4f1A6c8D3e5F0a");
        rotated["server_time"] = "2026-12-15T20:05:00Z";
        rotated["expires_at"] = "2026-12-15T20:20:00Z";
        res.status = 200;
        res.set_content(rotated.dump(), "application/json");
    });
    REQUIRE(server.start());
    std::vector<media::DirectPlayPin> pins;
    platform::ShellRuntime rt(ui::FrameTime{});
    rt.setDirectPlayPinSink([&](const media::DirectPlayPin& pin) { pins.push_back(pin); });
    struct RenewalOutcome {
        bool called = false;
        uint64_t attempt = 0;
        uint64_t oldGeneration = 0;
        bool ok = false;
        media::DirectPlayBinding renewed;
        std::string reason;
    } outcome;
    rt.setEtherRenewalResultSink(
        [&](uint64_t attempt, uint64_t oldGeneration,
            const media::DirectPlayBinding* renewed, const std::string& reasonCode,
            const std::string& detail) {
            (void)detail;
            outcome.called = true;
            outcome.attempt = attempt;
            outcome.oldGeneration = oldGeneration;
            outcome.ok = renewed != nullptr;
            if (renewed) outcome.renewed = *renewed;
            outcome.reason = reasonCode;
        });
    rt.setEtherSession(sessionFor(server, "profile-a"));
    REQUIRE(waitFor(rt, [&] {
        return elementText(rt, "home-ether-status") == "Ether: loaded(1)";
    }));
    press(rt, ui::RemoteKey::Enter);
    REQUIRE(rt.route() == "detail");
    REQUIRE(waitFor(rt, [&] { return ui::findElement(rt.root(), "detail-play") != nullptr; }));
    press(rt, ui::RemoteKey::Enter);
    std::optional<media::MediaSource> opened;
    REQUIRE(waitFor(rt, [&] {
        if (auto candidate = rt.takePendingOpen()) {
            opened = candidate;
            return true;
        }
        return false;
    }));
    REQUIRE(opened.has_value());
    REQUIRE(opened->directPlay.has_value());
    const media::DirectPlayBinding active = *opened->directPlay;
    REQUIRE(rt.requestEtherGrantRenewal(active, 7, 1));
    REQUIRE(waitFor(rt, [&] { return outcome.called; }));
    CHECK(outcome.attempt == 7);
    CHECK(outcome.oldGeneration == 1);
    CHECK(outcome.ok);
    CHECK(outcome.reason.empty());
    CHECK(outcome.renewed.grantGeneration == 2);
    CHECK(outcome.renewed.grantId == "g_2");
    CHECK(outcome.renewed.mediaUrl == newUrl);
    CHECK(outcome.renewed.editionId == "ed-r");
    CHECK(outcome.renewed.representationId == "rep-r");
    REQUIRE(pins.size() >= 2);
    CHECK(pins.back().strongEtag == "\"ed-etag-1\"");
    CHECK(pins.back().editionId == "ed-r");
    CHECK(pins.back().updatedAtMs > 0);
    {
        std::lock_guard<std::mutex> lock(m);
        REQUIRE(renewBodies.size() == 1);
        const json& body = renewBodies[0];
        CHECK(body["grant_id"] == "g_1");
        CHECK(body["renewal_handle"] == "rh_9f3c1A7b5D2e4F6a8B0c");
        CHECK(body["edition_id"] == "ed-r");
        CHECK(body["representation_id"] == "rep-r");
        CHECK(body["strong_etag"] == "\"ed-etag-1\"");
        CHECK(body["byte_length"] == int64_t{19044761600LL});
    }
    // A typed renewal failure is delivered to the same sink with no URL leak.
    const media::DirectPlayBinding rotated = outcome.renewed;
    outcome = RenewalOutcome{};
    {
        std::lock_guard<std::mutex> lock(m);
        refuseRenew = true;
    }
    REQUIRE(rt.requestEtherGrantRenewal(rotated, 7, 2));
    REQUIRE(waitFor(rt, [&] { return outcome.called; }));
    CHECK_FALSE(outcome.ok);
    CHECK(outcome.reason == "VALIDATOR_CHANGED");
    CHECK_FALSE(watched.sawManaged());
}


TEST_CASE("m1 fresh Ether Detail says Play, never a fake Resume 0:00:00 or Start Over") {
    FixtureServer server;
    const std::string itemId = "content-m1-fresh";
    server.homeBody = homeWithTitle(itemId, "Fresh Ether Film");
    server.detailBody = detailWithEditions(itemId, "Fresh Ether Film", {{"9001", "2160p"}});
    server.srv.Get("/api/v2/playback/capabilities", [&](const httplib::Request&,
                                                        httplib::Response& res) {
        res.set_content(directPlayCaps(), "application/json");
    });
    server.srv.Post("/api/v2/direct-play/grants", [&](const httplib::Request&,
                                                      httplib::Response& res) {
        res.status = 500;
    });
    REQUIRE(server.start());
    platform::ShellRuntime rt(ui::FrameTime{});
    rt.setEtherSession(sessionFor(server, "profile-a"));
    REQUIRE(waitFor(rt, [&] {
        return elementText(rt, "home-ether-status") == "Ether: loaded(1)";
    }));
    press(rt, ui::RemoteKey::Enter);
    REQUIRE(rt.route() == "detail");
    REQUIRE(waitFor(rt, [&] {
        return ui::findElement(rt.root(), "detail-play") != nullptr;
    }));
    CHECK(elementText(rt, "detail-play") == "Play");
    CHECK(ui::findElement(rt.root(), "detail-start-over") == nullptr);
    CHECK(elementText(rt, "detail-resume") != "Resume 0:00:00");
    CHECK(elementText(rt, "detail-resume") != "Resume from 0:00:00");
}

TEST_CASE("h3 late Ether grant for a superseded choice cannot open after B is chosen") {
    FixtureServer server;
    const std::string itemId = "content-h3";
    const std::string urlA = "https://media.example/h3-a?sig=A-SECRET";
    const std::string urlB = "https://media.example/h3-b?sig=B-SECRET";
    server.homeBody = homeWithTitle(itemId, "H3 Movie");
    server.detailBody = detailWithEditions(itemId, "H3 Movie",
                                           {{"9001", "2160p"}, {"9002", "1080p"}});
    server.srv.Get("/api/v2/playback/capabilities", [&](const httplib::Request&,
                                                        httplib::Response& res) {
        res.set_content(directPlayCaps(), "application/json");
    });
    std::mutex m;
    std::condition_variable cv;
    bool holdA = true;
    bool releaseA = false;
    bool aStarted = false;
    bool aAnswered = false;
    std::vector<json> bodies;
    server.srv.Post("/api/v2/direct-play/grants", [&](const httplib::Request& req,
                                                      httplib::Response& res) {
        const json body = json::parse(req.body);
        {
            std::unique_lock<std::mutex> lock(m);
            bodies.push_back(body);
            if (body.value("file_id", "") == "9001") {
                aStarted = true;
                cv.notify_all();
                if (holdA) cv.wait_for(lock, 5s, [&] { return releaseA; });
                res.status = 201;
                res.set_content(directPlayGrantJson(itemId, "9001", "ed-A", "rep-A", urlA)
                                    .dump(), "application/json");
                aAnswered = true;
                cv.notify_all();
                return;
            }
        }
        res.status = 201;
        res.set_content(directPlayGrantJson(itemId, "9002", "ed-B", "rep-B", urlB).dump(),
                        "application/json");
    });
    REQUIRE(server.start());
    platform::ShellRuntime rt(ui::FrameTime{});
    rt.setEtherSession(sessionFor(server, "profile-a"));
    REQUIRE(waitFor(rt, [&] {
        return elementText(rt, "home-ether-status") == "Ether: loaded(1)";
    }));
    press(rt, ui::RemoteKey::Enter);
    REQUIRE(rt.route() == "detail");
    REQUIRE(waitFor(rt, [&] {
        return ui::findElement(rt.root(), "detail-play") != nullptr &&
               elementText(rt, etherRowId(itemId, "9002")).find("1080p") != std::string::npos;
    }));
    // Choose A: its grant is held in flight.
    press(rt, ui::RemoteKey::Enter);
    {
        std::unique_lock<std::mutex> lock(m);
        REQUIRE(cv.wait_for(lock, 3s, [&] { return aStarted; }));
    }
    // Move to B while A resolves, then deliver A's completed result just before
    // the Enter choosing B is applied.
    press(rt, ui::RemoteKey::Down);
    press(rt, ui::RemoteKey::Down);
    REQUIRE(rt.focusedId() == etherRowId(itemId, "9002"));
    {
        std::lock_guard<std::mutex> lock(m);
        releaseA = true;
    }
    cv.notify_all();
    {
        std::unique_lock<std::mutex> lock(m);
        REQUIRE(cv.wait_for(lock, 3s, [&] { return aAnswered; }));
    }
    std::this_thread::sleep_for(20ms); // A's result is queued but not polled yet
    std::string error;
    REQUIRE(rt.submit(platform::ShellRuntime::CommandOp::Key, ui::RemoteKey::Enter, {},
                      error) != 0);
    std::optional<platform::ShellRuntime::PendingPlay> opened;
    REQUIRE(waitFor(rt, [&] {
        if (auto candidate = rt.takePendingPlay()) {
            opened = std::move(candidate);
            return true;
        }
        return false;
    }));
    REQUIRE(opened.has_value());
    REQUIRE(opened->source.directPlay.has_value());
    CHECK(opened->source.directPlay->editionId == "ed-B");
    CHECK(opened->source.directPlay->representationId == "rep-B");
    CHECK(opened->source.uri == urlB);
    CHECK(opened->source.uri != urlA);
    for (int i = 0; i < 10; ++i) rt.step(ui::FrameTime{});
    CHECK_FALSE(rt.takePendingOpen().has_value());
    CHECK(rt.snapshot(0, 0).player.find("A-SECRET") == std::string::npos);
}

TEST_CASE("h3 Back while an Ether grant resolves leaves no staged open behind") {
    FixtureServer server;
    const std::string itemId = "content-h3-back";
    server.homeBody = homeWithTitle(itemId, "H3 Back Movie");
    server.detailBody = detailWithEditions(itemId, "H3 Back Movie", {{"9001", "2160p"}});
    server.srv.Get("/api/v2/playback/capabilities", [&](const httplib::Request&,
                                                        httplib::Response& res) {
        res.set_content(directPlayCaps(), "application/json");
    });
    std::mutex m;
    std::condition_variable cv;
    bool started = false;
    bool release = false;
    server.srv.Post("/api/v2/direct-play/grants", [&](const httplib::Request&,
                                                      httplib::Response& res) {
        {
            std::unique_lock<std::mutex> lock(m);
            started = true;
            cv.notify_all();
            cv.wait_for(lock, 5s, [&] { return release; });
        }
        res.status = 201;
        res.set_content(directPlayGrantJson(itemId, "9001", "ed-back", "rep-back",
                                            "https://media.example/late?sig=LATE-SECRET")
                            .dump(),
                        "application/json");
    });
    REQUIRE(server.start());
    platform::ShellRuntime rt(ui::FrameTime{});
    rt.setEtherSession(sessionFor(server, "profile-a"));
    REQUIRE(waitFor(rt, [&] {
        return elementText(rt, "home-ether-status") == "Ether: loaded(1)";
    }));
    press(rt, ui::RemoteKey::Enter);
    REQUIRE(rt.route() == "detail");
    REQUIRE(waitFor(rt, [&] {
        return ui::findElement(rt.root(), "detail-play") != nullptr;
    }));
    press(rt, ui::RemoteKey::Enter);
    {
        std::unique_lock<std::mutex> lock(m);
        REQUIRE(cv.wait_for(lock, 3s, [&] { return started; }));
    }
    press(rt, ui::RemoteKey::Back);
    REQUIRE(rt.route() == "home");
    {
        std::lock_guard<std::mutex> lock(m);
        release = true;
    }
    cv.notify_all();
    for (int i = 0; i < 30; ++i) {
        rt.step(ui::FrameTime{});
        CHECK_FALSE(rt.takePendingOpen().has_value());
        std::this_thread::sleep_for(2ms);
    }
    CHECK(rt.route() == "home");
    CHECK(rt.snapshot(0, 0).player.find("LATE-SECRET") == std::string::npos);
}

namespace {

media::DirectPlayPin selectorPin(const std::string& itemId, const std::string& title,
                                 const std::string& profile = "profile-a") {
    media::DirectPlayPin pin;
    pin.scopeKey = "ether|server-fixture|account-fixture|" + profile;
    pin.itemId = itemId;
    pin.selection = "explicit";
    pin.fileId = "9001";
    pin.editionId = "ed-A";
    pin.representationId = "rep-A";
    pin.byteLength = int64_t{19044761600LL};
    pin.strongEtag = "\"ed-etag-1\"";
    pin.contentEncoding = "identity";
    pin.title = title;
    pin.versionLabel = "2160p";
    pin.updatedAtMs = 1000;
    return pin;
}

} // namespace

TEST_CASE("h4 Ether Continue Watching opens from cold Home, revalidates exact pin and rotates grant") {
    FixtureServer server;
    const std::string itemId = "content-h4";
    server.homeBody = homeWithTitle(itemId, "Home Card Title");
    // Rotated offer list: B first, exact pinned A second.
    server.detailBody = detailWithEditions(itemId, "Saved Ether Movie",
                                           {{"9002", "1080p"}, {"9001", "2160p"}});
    server.srv.Get("/api/v2/playback/capabilities", [&](const httplib::Request&,
                                                        httplib::Response& res) {
        res.set_content(directPlayCaps(), "application/json");
    });
    std::mutex m;
    std::vector<json> bodies;
    server.srv.Post("/api/v2/direct-play/grants", [&](const httplib::Request& req,
                                                      httplib::Response& res) {
        const json body = json::parse(req.body);
        {
            std::lock_guard<std::mutex> lock(m);
            bodies.push_back(body);
        }
        res.status = 201;
        res.set_content(directPlayGrantJson(itemId, "9001", "ed-A", "rep-A",
                                            "https://media.example/h4-new?sig=NEW-H4-SECRET",
                                            "g_rotated", "rh_rotated")
                            .dump(),
                        "application/json");
    });
    REQUIRE(server.start());
    const media::DirectPlayPin pin = selectorPin(itemId, "Saved Ether Movie");
    auto library = std::make_shared<media::LibraryStore>();
    std::string error;
    REQUIRE(library->load("/nonexistent/silo-h4-library.json", error));
    REQUIRE(library->recordPin(pin));
    library->recordProgress(pin.identityKey(), "ether:opaque-binding-label",
                            "ether:opaque:label", media::IdentityStrength::Verified,
                            60'000'000'000LL, 600'000'000'000LL, 2000, pin.identityKey());

    platform::ShellRuntime rt(ui::FrameTime{});
    // Saved progress/pin installed before the first Home paint and before the
    // Ether session arrives.
    rt.setLibrary(library);
    rt.setEtherSession(sessionFor(server, "profile-a"));
    REQUIRE(waitFor(rt, [&] {
        return elementText(rt, "home-ether-status") == "Ether: loaded(1)";
    }));
    REQUIRE(rt.focusedId() == "home-cw-0");
    CHECK(elementText(rt, "home-cw-0") == "Saved Ether Movie");
    CHECK(elementText(rt, "home-cw-0").find("ether:") == std::string::npos);
    press(rt, ui::RemoteKey::Enter);
    REQUIRE(rt.route() == "detail");
    REQUIRE(waitFor(rt, [&] {
        return ui::findElement(rt.root(), "detail-play") != nullptr &&
               elementText(rt, "detail-resume").find("Resume from") != std::string::npos;
    }));
    CHECK(elementText(rt, "detail-title") == "Saved Ether Movie");
    CHECK(elementText(rt, "detail-resume").find("no longer saved") == std::string::npos);
    CHECK(elementText(rt, "detail-play").find("Resume") != std::string::npos);
    press(rt, ui::RemoteKey::Enter);
    std::optional<platform::ShellRuntime::PendingPlay> opened;
    REQUIRE(waitFor(rt, [&] {
        if (auto candidate = rt.takePendingPlay()) {
            opened = std::move(candidate);
            return true;
        }
        return false;
    }));
    REQUIRE(opened.has_value());
    REQUIRE(opened->source.directPlay.has_value());
    CHECK(opened->source.directPlay->editionId == "ed-A");
    CHECK(opened->source.directPlay->representationId == "rep-A");
    CHECK(opened->source.uri == "https://media.example/h4-new?sig=NEW-H4-SECRET");
    CHECK(opened->source.directPlay->displayTitle == "Saved Ether Movie");
    CHECK(opened->intent == media::PlayIntent::ResumeExact);
    CHECK(opened->checkpointNs == std::optional<std::int64_t>(60'000'000'000LL));
    {
        std::lock_guard<std::mutex> lock(m);
        REQUIRE(bodies.size() == 1);
        CHECK(bodies[0]["selection"] == "explicit");
        CHECK(bodies[0]["item_id"] == itemId);
        CHECK(bodies[0]["edition_id"] == "ed-A");
        CHECK(bodies[0]["representation_id"] == "rep-A");
        CHECK(bodies[0]["byte_length"] == int64_t{19044761600LL});
        CHECK(bodies[0]["strong_etag"] == "\"ed-etag-1\"");
        CHECK(!bodies[0].contains("file_id"));
    }
    CHECK(rt.snapshot(0, 0).player.find("NEW-H4-SECRET") == std::string::npos);
}

TEST_CASE("h4 Ether Continue Watching never substitutes an alternate or hides profile mismatch") {
    FixtureServer server;
    const std::string itemId = "content-h4-unavail";
    server.homeBody = homeWithTitle(itemId, "Home Card Title");
    // Pinned A is gone; only B remains offered.
    server.detailBody = detailWithEditions(itemId, "Saved Ether Movie",
                                           {{"9002", "1080p"}});
    server.srv.Get("/api/v2/playback/capabilities", [&](const httplib::Request&,
                                                        httplib::Response& res) {
        res.set_content(directPlayCaps(), "application/json");
    });
    std::atomic<int> grants{0};
    server.srv.Post("/api/v2/direct-play/grants", [&](const httplib::Request&,
                                                      httplib::Response& res) {
        grants.fetch_add(1);
        res.status = 409;
        res.set_content(json{{"type", "/problems/direct_play/edition_unavailable"},
                             {"title", "Direct play unavailable"},
                             {"status", 409},
                             {"reason", "EDITION_UNAVAILABLE"},
                             {"retryable", false},
                             {"detail", "removed"}}
                            .dump(),
                        "application/problem+json");
    });
    REQUIRE(server.start());
    const media::DirectPlayPin pin = selectorPin(itemId, "Saved Ether Movie");
    auto library = std::make_shared<media::LibraryStore>();
    std::string error;
    REQUIRE(library->load("/nonexistent/silo-h4-unavail.json", error));
    REQUIRE(library->recordPin(pin));
    library->recordProgress(pin.identityKey(), "Saved Ether Movie", "ether:opaque",
                            media::IdentityStrength::Verified, 60'000'000'000LL,
                            600'000'000'000LL, 2000, pin.identityKey());

    platform::ShellRuntime rt(ui::FrameTime{});
    rt.setLibrary(library);
    rt.setEtherSession(sessionFor(server, "profile-a"));
    REQUIRE(waitFor(rt, [&] {
        return elementText(rt, "home-ether-status") == "Ether: loaded(1)";
    }));
    REQUIRE(rt.focusedId() == "home-cw-0");
    CHECK(elementText(rt, "home-cw-0") == "Saved Ether Movie");
    press(rt, ui::RemoteKey::Enter);
    REQUIRE(rt.route() == "detail");
    REQUIRE(waitFor(rt, [&] {
        return elementText(rt, "detail-resume") == "Pinned version unavailable";
    }));
    CHECK(elementText(rt, "detail-title") == "Saved Ether Movie");
    CHECK(elementText(rt, "detail-resume").find("no longer saved") == std::string::npos);
    CHECK(ui::findElement(rt.root(), "detail-play") == nullptr);
    CHECK(grants.load() == 0);

    // Another profile never inherits the saved selector; it names the change
    // and does not offer Play for an alternate edition.
    platform::ShellRuntime other(ui::FrameTime{});
    other.setLibrary(library);
    other.setEtherSession(sessionFor(server, "profile-b"));
    REQUIRE(waitFor(other, [&] {
        return elementText(other, "home-ether-status") == "Ether: loaded(1)";
    }));
    REQUIRE(other.focusedId() == "home-cw-0");
    CHECK(elementText(other, "home-cw-0") == "Saved Ether Movie");
    press(other, ui::RemoteKey::Enter);
    REQUIRE(other.route() == "detail");
    REQUIRE(waitFor(other, [&] {
        return elementText(other, "detail-resume") == "Saved for a different Ether profile";
    }));
    CHECK(elementText(other, "detail-title") == "Saved Ether Movie");
    CHECK(ui::findElement(other.root(), "detail-play") == nullptr);
    CHECK(grants.load() == 0);
}

TEST_CASE("h2 Ether retry uses the exact prior pin; rotated grant for A succeeds and removed A never substitutes B") {
    FixtureServer server;
    const std::string itemId = "content-h2-ether";
    const std::string oldUrl = "https://media.example/h2-old?sig=OLD";
    const std::string newUrl = "https://media.example/h2-rotated?sig=NEW";
    server.homeBody = homeWithTitle(itemId, "Retry Movie");
    server.detailBody = detailWithEditions(itemId, "Retry Movie",
                                           {{"9001", "2160p"}, {"9002", "1080p"}});
    server.srv.Get("/api/v2/playback/capabilities", [&](const httplib::Request&,
                                                        httplib::Response& res) {
        res.set_content(directPlayCaps(), "application/json");
    });
    std::mutex m;
    std::vector<json> bodies;
    bool removedA = false;
    server.srv.Post("/api/v2/direct-play/grants", [&](const httplib::Request& req,
                                                      httplib::Response& res) {
        const json body = json::parse(req.body);
        {
            std::lock_guard<std::mutex> lock(m);
            bodies.push_back(body);
        }
        if (removedA) {
            res.status = 409;
            res.set_content(json{{"type", "/problems/direct_play/edition_unavailable"},
                                 {"title", "Direct play unavailable"},
                                 {"status", 409},
                                 {"reason", "EDITION_UNAVAILABLE"},
                                 {"retryable", false},
                                 {"detail", "edition removed"}}
                                .dump(),
                            "application/problem+json");
            return;
        }
        const bool first = bodies.size() == 1;
        res.status = 201;
        res.set_content(
            directPlayGrantJson(itemId, "9001", "ed-A", "rep-A",
                                first ? oldUrl : newUrl, first ? "g_old" : "g_new",
                                first ? "rh_old_9f3c1A7b5D2e4F6a8B0c"
                                      : "rh_new_7b2d9E4f1A6c8D3e5F0a")
                .dump(),
            "application/json");
    });
    REQUIRE(server.start());
    platform::ShellRuntime rt(ui::FrameTime{});
    rt.setEtherSession(sessionFor(server, "profile-a"));
    REQUIRE(waitFor(rt, [&] {
        return elementText(rt, "home-ether-status") == "Ether: loaded(1)";
    }));
    press(rt, ui::RemoteKey::Enter);
    REQUIRE(rt.route() == "detail");
    REQUIRE(waitFor(rt, [&] {
        return ui::findElement(rt.root(), "detail-play") != nullptr;
    }));
    press(rt, ui::RemoteKey::Enter);
    std::optional<platform::ShellRuntime::PendingPlay> first;
    REQUIRE(waitFor(rt, [&] {
        if (auto candidate = rt.takePendingPlay()) {
            first = std::move(candidate);
            return true;
        }
        return false;
    }));
    REQUIRE(first.has_value());
    REQUIRE(first->source.directPlay.has_value());
    const media::DirectPlayBinding prior = *first->source.directPlay;
    CHECK(first->source.uri == oldUrl);

    // Expired offer: remove the explicit offer from Detail? The exact pinned
    // retry still issues a fresh exact-pinned grant for the same A edition and
    // gets a rotated URL/grant.
    REQUIRE(rt.retryEtherDirectPlayBinding(prior, 42'000'000'000LL));
    std::optional<platform::ShellRuntime::PendingPlay> retried;
    REQUIRE(waitFor(rt, [&] {
        if (auto candidate = rt.takePendingPlay()) {
            retried = std::move(candidate);
            return true;
        }
        return false;
    }));
    REQUIRE(retried.has_value());
    REQUIRE(retried->source.directPlay.has_value());
    CHECK(retried->source.uri == newUrl);
    CHECK(retried->source.directPlay->editionId == "ed-A");
    CHECK(retried->source.directPlay->representationId == "rep-A");
    CHECK(retried->intent == media::PlayIntent::RetryExact);
    CHECK(retried->checkpointNs == std::optional<std::int64_t>(42'000'000'000LL));
    {
        std::lock_guard<std::mutex> lock(m);
        REQUIRE(bodies.size() == 2);
        CHECK(bodies[1]["selection"] == "explicit");
        CHECK(bodies[1]["edition_id"] == "ed-A");
        CHECK(bodies[1]["representation_id"] == "rep-A");
        CHECK(bodies[1]["byte_length"] == int64_t{19044761600LL});
        CHECK(bodies[1]["strong_etag"] == "\"ed-etag-1\"");
        CHECK(!bodies[1].contains("file_id"));
    }

    // Removed A while B remains offered: exact retry fails closed, no B grant
    // and no pending open is staged.
    {
        std::lock_guard<std::mutex> lock(m);
        removedA = true;
    }
    REQUIRE(rt.retryEtherDirectPlayBinding(prior, 42'000'000'000LL));
    REQUIRE(waitFor(rt, [&] {
        return elementText(rt, "detail-status").find("EDITION_UNAVAILABLE") !=
               std::string::npos;
    }));
    CHECK_FALSE(rt.takePendingOpen().has_value());
    {
        std::lock_guard<std::mutex> lock(m);
        REQUIRE(bodies.size() == 3);
        for (const json& body : bodies) {
            CHECK(body.value("file_id", "") != "9002");
            CHECK(body.value("edition_id", "") != "ed-B");
        }
    }
    CHECK(rt.snapshot(0, 0).player.find("EDITION_UNAVAILABLE") != std::string::npos);
}

#endif // SILO_HAVE_LIBCURL

TEST_CASE("Ether artwork limits the target to an issued image path under the configured prefix") {
    ether::EtherSettings settings;
    settings.baseUrl = "https://media.test/silo/";
    CHECK(ether::artworkPath(settings, "/silo/api/v2/images/A_b-9?w=500", true) ==
          "/api/v2/images/A_b-9?w=1920");
    CHECK(ether::artworkPath(settings, "/api/v2/images/Ab", false) == "/api/v2/images/Ab?w=500");
    for (const auto* path : {"https://other.test/api/v2/images/a", "//other.test/x",
                            "/api/v2/images/..", "/api/v2/images/a/other", "/api/v2/images/%2f",
                            "/api/v2/images/a?w=10&token=secret", "/api/v2/images/a#fragment"})
        CHECK(ether::artworkPath(settings, path, false).empty());
    CHECK_FALSE(ether::decodeArtwork("not an image", true));
    CHECK_FALSE(ether::decodeArtwork("\xff\xd8truncated", false));
    CHECK_FALSE(ether::decodeArtwork(std::string(4 * 1024 * 1024 + 1, 'x'), true));
}

TEST_CASE("Ether artwork cancels a stale profile, decodes PNG off-thread and reuses it") {
    using namespace std::chrono_literals;
    std::ifstream file(std::filesystem::path(SILO_FIXTURE_DIR) / "../../icon.png", std::ios::binary);
    REQUIRE(file.good());
    const std::string png(std::istreambuf_iterator<char>{file}, {});
    std::atomic<int> requests{0};
    std::atomic<bool> cancelled{false};
    ether::EtherSettings settings;
    settings.baseUrl = "https://media.test/silo";
    settings.token = "fixture";
    ether::Artwork artwork;
    const auto transport = [&](const ether::HttpRequest& request) {
        ether::HttpResponse reply;
        if (request.url != "https://media.test/silo/api/v2/images/A?w=500") return reply;
        if (++requests == 1) {
            for (int i = 0; i < 2000 && !request.cancel.stop_requested(); ++i)
                std::this_thread::sleep_for(1ms);
            cancelled.store(request.cancel.stop_requested());
        }
        reply.status = 200;
        reply.body = png;
        return reply;
    };
    const auto frame = [&] {
        artwork.beginFrame();
        auto image = artwork.lookup("/api/v2/images/A", false);
        artwork.endFrame();
        return image;
    };
    artwork.configure(settings, transport);
    CHECK_FALSE(frame());
    for (int i = 0; i < 1000 && !requests.load(); ++i) std::this_thread::sleep_for(1ms);
    REQUIRE(requests.load() == 1);
    settings.profileId = "second";
    artwork.configure(settings, transport);
    std::shared_ptr<const ui::Image> decoded;
    for (int i = 0; i < 1000 && !decoded; ++i) {
        decoded = frame();
        std::this_thread::sleep_for(1ms);
    }
    REQUIRE(decoded);
    CHECK(decoded->rgba.size() == 80 * 80 * 4);
    CHECK(frame() == decoded);
    CHECK(cancelled.load());
    CHECK(requests.load() == 2);
}

TEST_CASE("CatalogueService fast-lane executes Detail while background Home is blocked") {
    using namespace std::chrono_literals;
    std::atomic<bool> homeInFlight{false};
    std::atomic<bool> releaseHome{false};
    std::atomic<int> capCalls{0};
    const std::string detailBody = detailWithEditions("item:fast", "Fast Movie", {{"f1", "2160p"}});
    const std::string homeBody = normalHomeBody();

    ether::Transport transport = [&](const ether::HttpRequest& req) {
        ether::HttpResponse res;
        if (req.url.find("/api/v2/playback/capabilities") != std::string::npos) {
            ++capCalls;
            res.status = 200;
            res.body = R"({"revision":"ether-playback-v3","state":"available","allowed":true,)"
                       R"("installation_id":"inst-1","protocol_versions":[3],)"
                       R"("features":["ether_direct_play_grants_v1"],)"
                       R"("deliveries":["original_http"],"direct_play_grants":{"revision":1}})";
            return res;
        }
        if (req.url.find("/api/v2/home/capabilities") != std::string::npos) {
            res.status = 200;
            res.body = R"({"state":"available","allowed":true,"section_item_limit_max":100,)"
                       R"("row_item_limit_max":100,"include_items_max":4,"collection_rows":true})";
            return res;
        }
        if (req.url.find("/api/v2/home/sections") != std::string::npos) {
            homeInFlight.store(true);
            for (int i = 0; i < 400 && !releaseHome.load() && !req.cancel.stop_requested(); ++i)
                std::this_thread::sleep_for(5ms);
            res.status = 200;
            res.body = homeBody;
            return res;
        }
        if (req.url.find("/api/v2/catalog/items/item%3Afast") != std::string::npos ||
            req.url.find("/api/v2/catalog/items/item:fast") != std::string::npos) {
            res.status = 200;
            res.body = detailBody;
            return res;
        }
        res.status = 404;
        return res;
    };

    ether::CatalogueService cat;
    cat.applySession(ether::EtherSession(transport, settingsFor("https://ether.test", "p1")));

    // Wait for background Home fetch to block in-flight.
    for (int i = 0; i < 200 && !homeInFlight.load(); ++i) std::this_thread::sleep_for(5ms);
    REQUIRE(homeInFlight.load());

    // Submit Detail while Home is still blocked: fast-lane MUST finish it
    // without waiting for Home to unblock.
    const std::uint64_t detailId = cat.requestDetail("item:fast");
    REQUIRE(detailId != 0);
    bool detailDone = false;
    for (int i = 0; i < 200 && !detailDone; ++i) {
        while (auto res = cat.poll()) {
            if (res->kind == ether::CatalogueRequestKind::Detail && res->requestId == detailId) {
                CHECK(res->ok());
                CHECK(res->detail.title == "Fast Movie");
                detailDone = true;
            }
        }
        if (!detailDone) std::this_thread::sleep_for(5ms);
    }
    CHECK(detailDone);
    CHECK(cat.hasCachedDetail("item:fast"));

    // Release Home and verify both results are preserved in the scope cache.
    releaseHome.store(true);
    bool homeDone = false;
    for (int i = 0; i < 200 && !homeDone; ++i) {
        while (auto res = cat.poll()) {
            if (res->kind == ether::CatalogueRequestKind::Home) homeDone = true;
        }
        if (!homeDone) std::this_thread::sleep_for(5ms);
    }
    CHECK(homeDone);
    CHECK(cat.cachedHome().has_value());
    CHECK(cat.hasCachedDetail("item:fast"));
    CHECK(capCalls.load() == 1);
}
