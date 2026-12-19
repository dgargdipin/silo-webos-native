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
#include "ui/version_picker.hpp"

namespace {
using namespace std::chrono;
using nlohmann::json;

json fixture(const char* name) {
    std::ifstream file(std::string(SILO_FIXTURE_DIR "/ether/") + name);
    REQUIRE(file.good());
    return json::parse(file);
}

struct EtherFilm {
    json detail = fixture("item-detail.json");
    json home = fixture("home-sections.json");
    json caps = fixture("playback-capabilities.json");
    media::DirectPlayPin saved;
    platform::ShellRuntime shell{ui::FrameTime{}};

    ether::HttpResponse reply(const ether::HttpRequest& request) const {
        ether::HttpResponse response;
        response.status = 200;
        response.contentType = "application/json";
        if (request.url.ends_with("/playback/capabilities")) {
            response.body = caps.dump();
        } else if (request.url.ends_with("/home/capabilities")) {
            response.body = R"({"state":"available","allowed":true,"section_item_limit_max":100})";
        } else if (request.url.find("/home/sections") != std::string::npos) {
            response.body = home.dump();
        } else if (request.url.find("/catalog/items/") != std::string::npos) {
            response.body = detail.dump();
        } else if (request.url.ends_with("/direct-play/grants")) {
            // An exact request can still reopen A. Today's only catalogue
            // offer is for cut B and asking for that file returns B.
            const auto body = json::parse(request.body);
            const bool exact = body.value("edition_id", "") == saved.editionId &&
                               body.value("representation_id", "") == saved.representationId;
            if (!exact && body.value("file_id", "") != "9002") {
                response.status = 404;
                response.error = ether::HttpError::Status;
                return response;
            }
            response.status = 201;
            response.body = json{{"revision", 1}, {"grant_id", "qa-new"},
                {"kind", "direct_original"}, {"selection", body.at("selection")},
                {"item_id", saved.itemId}, {"edition_id", exact ? saved.editionId : "ed-B"},
                {"representation_id", exact ? saved.representationId : "rep-B"},
                {"byte_length", saved.byteLength}, {"strong_etag", exact ? saved.strongEtag : "\"B\""},
                {"content_encoding", "identity"},
                {"media_url", exact ? "https://media.test/a" : "https://media.test/b"},
                {"server_time", "2026-12-18T10:00:00Z"},
                {"expires_at", "2026-12-18T10:15:00Z"},
                {"renewal_handle", "rh_qa_4f81a6c2d93e0b75"}}.dump();
        } else {
            response.status = 404;
            response.error = ether::HttpError::Status;
        }
        return response;
    }

    std::string label(const char* id) const {
        const auto* element = ui::findElement(shell.root(), id);
        return element && element->visible ? element->text : "";
    }

    template<class Predicate>
    bool waitFor(Predicate ready) {
        const auto limit = steady_clock::now() + 3s;
        do {
            shell.step(steady_clock::now());
            if (ready()) return true;
            std::this_thread::sleep_for(2ms);
        } while (steady_clock::now() < limit);
        return false;
    }

    void openDetail(const std::string& fileId) {
        caps["features"].push_back("ether_direct_delivery_only_v1");
        caps["features"].push_back("ether_direct_play_grants_v1");
        caps["direct_play_grants"] = {{"revision", 1}};
        saved.scopeKey = "ether|server|account|living-room";
        saved.itemId = detail.at("content_id");
        saved.title = "Sanitized Movie";
        saved.selection = "explicit";
        saved.fileId = fileId;
        saved.editionId = "ed-A";
        saved.representationId = "rep-A";
        saved.byteLength = 19044761600LL;
        saved.strongEtag = "\"A\"";
        auto library = std::make_shared<media::LibraryStore>();
        REQUIRE(library->recordPin(saved));
        library->recordProgress(saved.identityKey(), saved.title, "ether:movie",
                                media::IdentityStrength::Verified, 900'000'000'000,
                                8280'000'000'000, 1000, saved.identityKey());
        ether::EtherSettings settings;
        settings.baseUrl = "https://ether.test";
        settings.serverId = "server";
        settings.accountId = "account";
        settings.profileId = "living-room";
        settings.deviceId = "qa-tv";
        settings.token = "qa-only";
        shell.setLibrary(library);
        shell.setEtherSession(ether::EtherSession([this](const auto& req) { return reply(req); },
                                                  settings));
        REQUIRE(waitFor([&] { return label("home-ether-status").starts_with("Ether: loaded"); }));
        REQUIRE(shell.focusedId() == "home-cw-0");
        REQUIRE(shell.enqueue(ui::RemoteKey::Enter));
        REQUIRE(waitFor([&] {
            return label("detail-play").starts_with("Resume") ||
                   label("detail-resume") == "Pinned version unavailable";
        }));
    }
};
} // namespace

/// Last night's exact reissue saved an edition and representation without
/// an offer ID. Today only a different cut is listed. Resume must still
/// request the saved binding or decline, even with just one offer.
TEST_CASE("QA Ether Resume cannot infer the saved cut from a lone offer") {
    EtherFilm movie;
    movie.detail["versions"][0]["file_id"] = "9002";
    movie.detail["versions"][0]["file_name"] = "Sanitized.Movie.Theatrical.mkv";
    movie.openDetail("");
    if (movie.label("detail-resume") == "Pinned version unavailable") {
        CHECK_FALSE(movie.shell.takePendingPlay());
        return;
    }
    const auto button = movie.label("detail-play");
    REQUIRE(movie.shell.focusedId() == "detail-play");
    REQUIRE(movie.shell.enqueue(ui::RemoteKey::Enter));
    std::optional<platform::ShellRuntime::PendingPlay> play;
    REQUIRE(movie.waitFor([&] {
        play = movie.shell.takePendingPlay();
        return play || movie.label("detail-status").starts_with("Direct play unavailable");
    }));
    if (!play) return;
    REQUIRE(play->source.directPlay);
    REQUIRE(play->intent == media::PlayIntent::ResumeExact);
    REQUIRE(play->checkpointNs == 900'000'000'000);
    const auto& grant = *play->source.directPlay;
    CAPTURE(button);
    CAPTURE(grant.fileId);
    CAPTURE(grant.representationId);
    CHECK(grant.editionId == movie.saved.editionId);
    CHECK(grant.representationId == movie.saved.representationId);
}

/// From Continue Watching open Versions on a popular Ether title. Use
/// Down to reach the twelfth original, including rows below the fold.
TEST_CASE("QA Ether Detail lets the remote reach the twelfth version") {
    EtherFilm movie;
    auto& offers = movie.detail["versions"];
    for (int i = 2; i <= 12; ++i) {
        auto release = offers.at(0);
        release["file_id"] = std::to_string(9000 + i);
        release["file_name"] = "Sanitized.Movie.Release." + std::to_string(i) + ".mkv";
        offers.push_back(release);
    }
    movie.openDetail("9001");
    REQUIRE(movie.shell.focusedId() == "detail-play");
    REQUIRE(movie.shell.enqueue(ui::RemoteKey::Down));
    movie.shell.step(steady_clock::now());
    REQUIRE(movie.shell.enqueue(ui::RemoteKey::Enter));
    movie.shell.step(steady_clock::now());
    REQUIRE(movie.shell.snapshot(0, 0).ui.topLayer == "detail-versions");
    const auto row = [&](int n) {
        return ui::VersionPicker::rowIdFor("ether:" + movie.saved.itemId + ":" +
                                           std::to_string(9000 + n));
    };
    for (int i = 0; i < 12 && movie.shell.focusedId() != row(12); ++i) {
        REQUIRE(movie.shell.enqueue(ui::RemoteKey::Down));
        movie.shell.step(steady_clock::now());
    }
    const auto* target = ui::findElement(movie.shell.root(), row(12));
    REQUIRE(target);
    CAPTURE(target->rect.y);
    CAPTURE(target->clip.h);
    CAPTURE(target->visible);
    CHECK(movie.shell.focusedId() == row(12));
    CHECK(target->visible);
}
