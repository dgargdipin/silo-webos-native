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

/// Watch the same Auto-selected Ether film over three evenings. After one
/// successful exact Resume, the next cold Home must still offer that cut.
TEST_CASE("QA Ether Auto remains resumable after an exact grant reissue") {
    using namespace std::chrono;
    using nlohmann::json;
    constexpr int64_t second = 1'000'000'000;
    const auto fixture = [](const char* name) {
        std::ifstream file(std::string(SILO_FIXTURE_DIR "/ether/") + name);
        REQUIRE(file.good());
        return json::parse(file);
    };
    auto detail = fixture("item-detail.json");
    auto alternate = detail.at("versions").at(0);
    alternate["file_id"] = "9002";
    alternate["file_name"] = "Sanitized.Movie.Alternate.mkv";
    detail["versions"].push_back(alternate);
    const auto home = fixture("home-sections.json");
    auto caps = fixture("playback-capabilities.json");
    caps["features"].push_back("ether_direct_delivery_only_v1");
    caps["features"].push_back("ether_direct_play_grants_v1");
    caps["direct_play_grants"] = {{"revision", 1}};

    media::DirectPlayPin initial;
    initial.scopeKey = "ether|server|account|living-room";
    initial.itemId = detail.at("content_id");
    initial.title = "Sanitized Movie";
    initial.selection = "auto";
    initial.editionId = "ed-A";
    initial.representationId = "rep-A";
    initial.byteLength = 19044761600LL;
    initial.strongEtag = "\"cut-A\"";
    initial.versionLabel = "Auto";
    ether::EtherSettings settings;
    settings.baseUrl = "https://ether.test";
    settings.serverId = "server";
    settings.accountId = "account";
    settings.profileId = "living-room";
    settings.deviceId = "qa-tv";
    settings.token = "qa-only";

    media::LibraryStore saved;
    REQUIRE(saved.recordPin(initial));
    for (int evening : {2, 3}) {
        const auto position = (evening == 2 ? 900 : 1800) * second;
        saved.recordProgress(initial.identityKey(), initial.title, "ether:movie",
                             media::IdentityStrength::Verified, position, 8280 * second,
                             evening * 1000, initial.identityKey());
        const auto rotation = std::to_string(evening);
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
                       json::parse(request.body).value("edition_id", "") == initial.editionId) {
                reply.status = 201;
                reply.body = json{{"revision", 1}, {"grant_id", "qa-grant-" + rotation},
                    {"kind", "direct_original"}, {"selection", "explicit"},
                    {"item_id", initial.itemId}, {"edition_id", initial.editionId},
                    {"representation_id", initial.representationId},
                    {"byte_length", initial.byteLength}, {"strong_etag", initial.strongEtag},
                    {"content_encoding", "identity"},
                    {"media_url", "https://media.test/film?sig=QA_" + rotation},
                    {"server_time", "2026-12-18T10:00:00Z"},
                    {"expires_at", "2026-12-18T10:15:00Z"},
                    {"renewal_handle", "rh_qa_4f81a6c2d93e0b75" + rotation}}.dump();
            } else {
                reply.status = 404;
                reply.error = ether::HttpError::Status;
            }
            return reply;
        };

        platform::ShellRuntime shell({});
        shell.setLibrary(std::make_shared<media::LibraryStore>(saved));
        shell.setDirectPlayPinSink([&](const auto& pin) { REQUIRE(saved.recordPin(pin)); });
        shell.setEtherSession(ether::EtherSession(transport, settings));
        const auto waitFor = [&](auto ready) {
            const auto deadline = steady_clock::now() + 3s;
            do {
                shell.step(steady_clock::now());
                if (ready()) return true;
                std::this_thread::sleep_for(2ms);
            } while (steady_clock::now() < deadline);
            return false;
        };
        const auto label = [&](const char* id) {
            const auto* element = ui::findElement(shell.root(), id);
            return element ? element->text : std::string{};
        };
        CAPTURE(evening);
        REQUIRE(waitFor([&] { return label("home-ether-status").starts_with("Ether: loaded"); }));
        REQUIRE(shell.focusedId() == "home-cw-0");
        REQUIRE(shell.enqueue(ui::RemoteKey::Enter));
        REQUIRE(waitFor([&] {
            return label("detail-play").starts_with("Resume") ||
                   label("detail-resume") == "Pinned version unavailable";
        }));
        REQUIRE(saved.pins().size() == 1);
        CAPTURE(saved.pins().front().selection);
        CAPTURE(saved.pins().front().fileId);
        CAPTURE(label("detail-resume"));
        REQUIRE(label("detail-play").starts_with("Resume"));
        REQUIRE(shell.focusedId() == "detail-play");
        REQUIRE(shell.enqueue(ui::RemoteKey::Enter));
        std::optional<platform::ShellRuntime::PendingPlay> play;
        REQUIRE(waitFor([&] { return (play = shell.takePendingPlay()).has_value(); }));
        REQUIRE(play->source.directPlay);
        REQUIRE(play->source.directPlay->identityKey() == initial.identityKey());
        REQUIRE(play->intent == media::PlayIntent::ResumeExact);
        REQUIRE(play->checkpointNs == position);
    }
}
