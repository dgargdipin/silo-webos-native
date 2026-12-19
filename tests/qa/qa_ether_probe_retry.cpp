#include <doctest.h>

#include <atomic>
#include <chrono>
#include <fstream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "ether/session.hpp"
#include "platform/application.hpp"

/// Select Resume at 15 minutes on cold Home. The first signed media URL
/// gets HTTP 403 before any picture. Press Retry and receive a fresh grant
/// for the exact same bytes. Keep the chosen position through the reissue.
TEST_CASE("QA Ether Retry keeps Resume when the first media probe gets 403") {
    using namespace std::chrono;
    using nlohmann::json;
    using ui::RemoteKey;
    using Open = platform::PlayerBinding::OpenState;
    const auto fixture = [](const char* name) {
        std::ifstream file(std::string(SILO_FIXTURE_DIR "/ether/") + name);
        REQUIRE(file.good());
        return json::parse(file);
    };
    const auto detail = fixture("item-detail.json");
    const auto home = fixture("home-sections.json");
    auto caps = fixture("playback-capabilities.json");
    caps["features"].push_back("ether_direct_delivery_only_v1");
    caps["features"].push_back("ether_direct_play_grants_v1");
    caps["direct_play_grants"] = {{"revision", 1}};

    media::DirectPlayPin pin;
    pin.scopeKey = "ether|server|family|adult";
    pin.itemId = detail.at("content_id");
    pin.title = detail.at("title");
    pin.selection = "explicit";
    pin.fileId = "9001";
    pin.editionId = "ed-A";
    pin.representationId = "rep-A";
    pin.byteLength = 19044761600LL;
    pin.strongEtag = "\"A\"";
    constexpr int64_t checkpoint = 900'000'000'000;
    auto library = std::make_shared<media::LibraryStore>();
    REQUIRE(library->recordPin(pin));
    library->recordProgress(pin.identityKey(), pin.title, "ether:movie",
                            media::IdentityStrength::Verified, checkpoint,
                            8280'000'000'000, 1000, pin.identityKey());

    std::atomic<int> grants{0};
    ether::Transport transport = [&](const ether::HttpRequest& request) {
        ether::HttpResponse reply;
        reply.status = 200;
        reply.contentType = "application/json";
        if (request.url.ends_with("/playback/capabilities")) {
            reply.body = caps.dump();
        } else if (request.url.ends_with("/home/capabilities")) {
            reply.body = R"({"state":"available","allowed":true,"section_item_limit_max":100})";
        } else if (request.url.find("/home/sections") != std::string::npos) {
            reply.body = home.dump();
        } else if (request.url.find("/catalog/items/") != std::string::npos) {
            reply.body = detail.dump();
        } else if (request.url.ends_with("/direct-play/grants") &&
                   json::parse(request.body).value("edition_id", "") == pin.editionId) {
            const auto number = std::to_string(++grants);
            reply.status = 201;
            reply.body = json{{"revision", 1}, {"grant_id", "qa-" + number},
                {"kind", "direct_original"}, {"selection", "explicit"},
                {"item_id", pin.itemId}, {"edition_id", pin.editionId},
                {"representation_id", pin.representationId}, {"byte_length", pin.byteLength},
                {"strong_etag", pin.strongEtag}, {"content_encoding", "identity"},
                {"media_url", "https://media.test/film?sig=QA_" + number},
                {"server_time", "2026-12-18T10:00:00Z"}, {"expires_at", "2026-12-18T10:15:00Z"},
                {"renewal_handle", "rh_qa_4f81a6c2d93e0b75" + number}}.dump();
        } else {
            reply.status = 404;
            reply.error = ether::HttpError::Status;
        }
        return reply;
    };
    ether::EtherSettings settings;
    settings.baseUrl = "https://ether.test";
    settings.serverId = "server";
    settings.accountId = "family";
    settings.profileId = "adult";
    settings.deviceId = "qa-tv";
    settings.token = "qa-only";

    std::vector<std::string> urls;
    std::vector<int64_t> starts;
    platform::PlayerBinding binding;
    binding.open = [](const auto&, const auto&, auto&) {
        FAIL("An Ether grant must never use ordinary HTTP open");
        return Open::Failed;
    };
    binding.openGrant = [&](const auto& uri, const auto&, const auto& grant, auto&) {
        REQUIRE(grant.identityKey() == pin.identityKey());
        REQUIRE(grant.strongEtag == pin.strongEtag);
        urls.push_back(uri);
        return Open::Probing;
    };
    binding.poll = [&](std::string& error) {
        if (urls.size() == 1) {
            error = "STRICT_GRANT_MEDIA_AUTH_REFUSED: HTTP 403";
            return Open::Failed;
        }
        return Open::AwaitingStartDecision;
    };
    binding.evidence = [&]() -> std::string {
        if (urls.size() != 1) return "{}";
        return R"({"directPlay":{"stage":"failed","reasonCode":"STRICT_GRANT_MEDIA_AUTH_REFUSED","failureReason":"HTTP 403"}})";
    };
    binding.active = [&] { return urls.size() == 2; };
    binding.hudModel = [] { return ui::PlayerHudModel{}; };
    binding.probe = [&] {
        platform::ProbeFacts probe;
        probe.resourceIdentity = pin.identityKey();
        probe.identityStrength = media::IdentityStrength::Verified;
        return probe;
    };
    binding.resumeFacts = [&](const auto&) {
        const auto* entry = library->find(pin.identityKey());
        REQUIRE(entry);
        return platform::ResumeFacts{entry->id, entry->identityStrength, entry->watched,
                                     entry->positionNs};
    };
    binding.start = [&](int64_t start, int, auto&) { starts.push_back(start); return true; };
    auto shell = std::make_unique<platform::ShellRuntime>(steady_clock::now());
    shell->setEtherSession(ether::EtherSession(transport, settings));
    platform::Application app(std::move(shell), std::move(binding));
    app.setLibrary(library);
    const auto waitFor = [&](auto ready) {
        const auto deadline = steady_clock::now() + 4s;
        do {
            app.step(steady_clock::now(), {true, "qa-window"});
            if (ready()) return true;
            std::this_thread::sleep_for(2ms);
        } while (steady_clock::now() < deadline);
        return false;
    };
    const auto label = [&](const char* id) {
        for (const auto& e : app.snapshot().state.elements)
            if (e.visible && e.id == id) return e.text;
        return std::string{};
    };
    REQUIRE(waitFor([&] { return label("home-ether-status").starts_with("Ether: loaded"); }));
    REQUIRE(app.snapshot().state.focusedElement == "home-cw-0");
    REQUIRE(app.enqueue(RemoteKey::Enter));
    REQUIRE(waitFor([&] { return label("detail-play").starts_with("Resume"); }));
    const auto button = label("detail-play");
    REQUIRE(button == "Resume 0:15:00");
    REQUIRE(app.snapshot().state.focusedElement == "detail-play");
    REQUIRE(app.enqueue(RemoteKey::Enter));
    REQUIRE(waitFor([&] { return app.snapshot().state.focusedElement == "recovery-retry"; }));
    REQUIRE(starts.empty());
    REQUIRE(app.enqueue(RemoteKey::Enter));
    REQUIRE(waitFor([&] { return !starts.empty(); }));
    REQUIRE(urls.size() == 2);
    REQUIRE(urls.front() != urls.back());
    REQUIRE(starts.size() == 1);
    CAPTURE(button);
    CAPTURE(grants.load());
    CAPTURE(app.snapshot().state.resume.identityKnown);
    CHECK(starts.front() == checkpoint);
}
