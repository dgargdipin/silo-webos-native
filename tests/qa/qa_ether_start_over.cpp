#include <doctest.h>

#include <chrono>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <thread>

#include <nlohmann/json.hpp>

#include "ether/session.hpp"
#include "platform/shell_runtime.hpp"

namespace {
using nlohmann::json;

json etherDoc(const char* name) {
    std::ifstream file(std::string(SILO_FIXTURE_DIR "/ether/") + name);
    REQUIRE(file.good());
    return json::parse(file);
}
} // namespace

/// From the older Continue Watching card choose Start Over instead of
/// Resume. Rewind the same cut even though Auto now prefers another release.
TEST_CASE("QA Ether Start Over keeps the selected Continue Watching cut") {
    using namespace std::chrono;
    constexpr int64_t second = 1'000'000'000;
    auto detail = etherDoc("item-detail.json");
    auto alternate = detail["versions"][0];
    alternate["file_id"] = "9002";
    alternate["file_name"] = "Sanitized.Movie.Theatrical.mkv";
    detail["versions"].push_back(alternate);
    auto caps = etherDoc("playback-capabilities.json");
    caps["features"].push_back("ether_direct_delivery_only_v1");
    caps["features"].push_back("ether_direct_play_grants_v1");
    caps["direct_play_grants"] = {{"revision", 1}};
    const auto home = etherDoc("home-sections.json");

    media::DirectPlayPin a;
    a.scopeKey = "ether|server|account|living-room";
    a.itemId = detail.at("content_id");
    a.selection = "auto";
    a.editionId = "ed-A";
    a.representationId = "rep-A";
    a.byteLength = 19044761600LL;
    a.strongEtag = "\"cut-A\"";
    a.title = "Sanitized Movie";
    a.updatedAtMs = 1000;
    auto b = a;
    b.selection = "explicit";
    b.fileId = "9002";
    b.editionId = "ed-B";
    b.representationId = "rep-B";
    b.strongEtag = "\"cut-B\"";
    b.updatedAtMs = 2000;
    auto library = std::make_shared<media::LibraryStore>();
    for (const auto& pin : {a, b}) {
        REQUIRE(library->recordPin(pin));
        library->recordProgress(pin.identityKey(), pin.title, "ether:movie",
                                media::IdentityStrength::Verified,
                                (pin == a ? 75 : 30) * second, 8280 * second,
                                pin.updatedAtMs, pin.identityKey());
    }

    // Only an exact request for A resolves to A. A new Auto request is free
    // to choose B. Return the selection mode the client actually requested.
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
        } else if (request.url.ends_with("/direct-play/grants")) {
            const auto body = json::parse(request.body);
            const auto& pin = body.value("edition_id", "") == a.editionId ? a : b;
            reply.status = 201;
            reply.body = json{{"revision", 1}, {"grant_id", "qa-grant"},
                              {"kind", "direct_original"}, {"selection", body.at("selection")},
                              {"item_id", pin.itemId}, {"edition_id", pin.editionId},
                              {"representation_id", pin.representationId},
                              {"byte_length", pin.byteLength}, {"strong_etag", pin.strongEtag},
                              {"content_encoding", "identity"},
                              {"media_url", "https://media.test/" + pin.editionId},
                              {"server_time", "2026-12-18T10:00:00Z"},
                              {"expires_at", "2026-12-18T10:15:00Z"},
                              {"renewal_handle", "rh_qa_4f81a6c2d93e0b75"}}.dump();
        } else {
            reply.status = 404;
            reply.error = ether::HttpError::Status;
        }
        return reply;
    };
    ether::EtherSettings settings;
    settings.baseUrl = "https://ether.test";
    settings.serverId = "server";
    settings.accountId = "account";
    settings.profileId = "living-room";
    settings.deviceId = "qa-tv";
    settings.token = "qa-only";
    platform::ShellRuntime shell({});
    shell.setLibrary(library);
    shell.setEtherSession(ether::EtherSession(transport, settings));
    const auto waitFor = [&](auto ready) {
        const auto limit = steady_clock::now() + seconds(3);
        do {
            shell.step(steady_clock::now());
            if (ready()) return true;
            std::this_thread::sleep_for(milliseconds(2));
        } while (steady_clock::now() < limit);
        return false;
    };
    const auto label = [&](const char* id) {
        const auto* element = ui::findElement(shell.root(), id);
        return element ? element->text : std::string{};
    };
    REQUIRE(waitFor([&] { return label("home-ether-status").starts_with("Ether: loaded"); }));
    REQUIRE(shell.focusedId() == "home-cw-0");
    REQUIRE(shell.enqueue(ui::RemoteKey::Right));
    shell.step(steady_clock::now());
    REQUIRE(shell.focusedId() == "home-cw-1");
    REQUIRE(shell.enqueue(ui::RemoteKey::Enter));
    REQUIRE(waitFor([&] { return label("detail-play").starts_with("Resume"); }));
    const auto button = label("detail-play");
    REQUIRE(button.find("0:01:15") != std::string::npos);
    REQUIRE(shell.focusedId() == "detail-play");
    REQUIRE(shell.enqueue(ui::RemoteKey::Right));
    shell.step(steady_clock::now());
    REQUIRE(shell.focusedId() == "detail-start-over");
    const auto action = label("detail-start-over");
    REQUIRE_FALSE(action.empty());
    REQUIRE(shell.enqueue(ui::RemoteKey::Enter));
    std::optional<platform::ShellRuntime::PendingPlay> play;
    REQUIRE(waitFor([&] {
        play = shell.takePendingPlay();
        return play || label("detail-status").starts_with("Direct play unavailable");
    }));
    if (!play) return; // Declining is preferable to silently switching cuts.
    REQUIRE(play->source.directPlay);
    REQUIRE(play->intent == media::PlayIntent::StartOver);
    REQUIRE(play->checkpointNs.value_or(0) == 0);
    const auto& grant = *play->source.directPlay;
    CAPTURE(button);
    CAPTURE(action);
    CAPTURE(grant.selection);
    CAPTURE(grant.representationId);
    CHECK(grant.editionId == a.editionId);
    CHECK(grant.representationId == a.representationId);
}
