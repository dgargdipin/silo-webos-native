#include <doctest.h>

#include <algorithm>
#include <fstream>
#include <functional>
#include <sstream>
#include <string>

#include <nlohmann/json.hpp>

#include "ether/contract.hpp"

#ifndef SILO_FIXTURE_DIR
#define SILO_FIXTURE_DIR "tests/fixtures"
#endif

namespace {

using json = nlohmann::json;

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

// The fixtures are captured from the Go handlers; a fixture that no longer
// exists is a broken test, not a passing one.
std::string mustFixture(const char* name) {
    const std::string body = fixture(name);
    REQUIRE_MESSAGE(!body.empty(), "missing fixture ", name);
    return body;
}

} // namespace

TEST_CASE("ether fixtures parse as the documented contract") {
    SUBCASE("login") {
        const auto parsed = ether::parseAuthSession(mustFixture("auth-login.json"));
        REQUIRE(parsed.ok());
        CHECK(parsed.value.accessToken == "sanitized-access-token");
        CHECK(parsed.value.refreshToken == "sanitized-refresh-token");
        CHECK(parsed.value.expiresInSeconds == 3600);
        CHECK(parsed.value.user.role == "admin");
        CHECK(parsed.value.user.downloadAllowed == false);
    }

    SUBCASE("device poll tokens") {
        const json doc = json::parse(mustFixture("auth-device-poll-approved.json"));
        REQUIRE(doc.at("status") == "approved");
        const auto parsed = ether::parseAuthSession(doc.at("tokens").dump());
        REQUIRE(parsed.ok());
        CHECK(parsed.value.user.username == "sanitized-viewer");
    }

    SUBCASE("playback capabilities") {
        const auto parsed = ether::parsePlaybackCapabilities(mustFixture("playback-capabilities.json"));
        REQUIRE(parsed.ok());
        CHECK(parsed.value.revision == "ether-playback-v3");
        CHECK(parsed.value.allowed);
        CHECK(parsed.value.protocolVersions == std::vector<int>{3});
        CHECK(parsed.value.deliveries.front() == "original_http");
        // The pre-grant fixture carries no direct_play_grants object and stays
        // parseable; it just does not negotiate grants (catalogue only).
        CHECK_FALSE(parsed.value.directPlayGrantsRevision.has_value());
        CHECK_FALSE(parsed.value.supportsDirectPlayGrants());
    }

    SUBCASE("home page") {
        const auto parsed = ether::parseHomePage(mustFixture("home-sections.json"));
        REQUIRE(parsed.ok());
        REQUIRE(parsed.value.sections.size() == 1);
        const ether::HomeSection& section = parsed.value.sections.front();
        CHECK(section.sectionType == "continue_watching");
        REQUIRE(section.items.size() == 2);
        CHECK(section.items[0].inProgress);
        CHECK(section.items[0].itemSource == "in_progress");
        CHECK(section.items[0].positionSeconds == doctest::Approx(1830.5));
        CHECK(section.items[0].durationSeconds == doctest::Approx(8280));
        CHECK(section.items[0].year == 2019);
        CHECK(section.items[0].runtimeMinutes == 138);
        CHECK(section.items[0].genres == std::vector<std::string>{"Drama"});
        CHECK(section.items[0].ratingTmdb == doctest::Approx(7.4));
        CHECK(section.items[1].stillUrl.empty() == false);
        CHECK(section.items[1].seriesId == "00000000000000010000000000001001");
        CHECK(section.items[1].seriesTitle == "Sanitized Series");
        CHECK(section.items[1].seasonNumber == 2);
        CHECK(section.items[1].episodeNumber == 4);
        CHECK(section.items[1].itemSource == "next_up");
    }

    SUBCASE("item detail") {
        const auto parsed = ether::parseItemDetail(mustFixture("item-detail.json"));
        REQUIRE(parsed.ok());
        CHECK(parsed.value.inProgress);
        REQUIRE(parsed.value.versions.size() == 1);
        const ether::MediaVersion& version = parsed.value.versions.front();
        CHECK(version.fileId == "9001");
        CHECK(version.container == "mkv");
        CHECK(version.hdr);
        CHECK(version.durationSeconds == 8280);
        CHECK(parsed.value.runtimeMinutes == 138);
        CHECK(parsed.value.genres == std::vector<std::string>{"Drama"});
        CHECK(parsed.value.contentRating == "PG-13");
        CHECK(parsed.value.releaseDate == "2019-03-01");
    }

    SUBCASE("original playback plan") {
        const auto parsed = ether::parseOriginalPlaybackPlan(mustFixture("playback-start-original.json"));
        REQUIRE(parsed.ok());
        CHECK(parsed.value.outcome == "playable");
        CHECK(parsed.value.protocolVersion == 3);
        CHECK(parsed.value.delivery == "original_http");
        CHECK(parsed.value.stream.protocol == "http_progressive");
        CHECK(parsed.value.stream.url == "/api/v2/stream/3f1c8a52-9d4e-4b17-8a61-0c5e2b7d94aa");
        CHECK(parsed.value.stream.headers.at("X-Silo-Device-Id") == "living-room-tv");
        CHECK(parsed.value.timeline.canSeekAnywhere);
        CHECK(parsed.value.timeline.playerStartSeconds == doctest::Approx(0));
        // The attempt key, the echoed ids and the selection are typed fields so
        // the resolver can validate them once against the request (§6.3).
        CHECK(parsed.value.planAttemptKey == parsed.value.planId);
        CHECK(parsed.value.requestedMediaFileId == "9001");
        CHECK(parsed.value.effectiveMediaFileId == "9001");
        CHECK(parsed.value.sourceMediaFileId == "9001");
        CHECK(parsed.value.audioTrackId == "file:9001:audio:0");
        CHECK(parsed.value.audioTrackIndex == 0);
        CHECK(parsed.value.subtitleMode == "render");
        CHECK(parsed.value.subtitleTrackId == "file:9001:subtitle:0");
    }

    SUBCASE("progress report") {
        const auto parsed = ether::parseProgressAck(mustFixture("progress-applied.json"));
        REQUIRE(parsed.ok());
        CHECK(parsed.value.outcome == "applied");
        CHECK(parsed.value.sequence == 17);
        CHECK(parsed.value.positionSeconds == doctest::Approx(1832.25));
        CHECK(parsed.value.isPaused == false);
    }

    SUBCASE("problem bodies") {
        const auto notFound = ether::parseApiProblem(mustFixture("error-not-found.json"));
        REQUIRE(notFound.ok());
        CHECK(notFound.value.status == 404);
        CHECK(notFound.value.type == "https://siloserver.org/docs/api/v2/problems/not_found");

        const auto validation = ether::parseApiProblem(mustFixture("error-validation-failed.json"));
        REQUIRE(validation.ok());
        CHECK(validation.value.status == 400);
        CHECK(validation.value.instance == "urn:silo:request:9a4d2c61-3f58-4f0b-8e77-6c1a5b9d2e13");
    }
}

TEST_CASE("ether contract refuses a plan that is not the original file") {
    SUBCASE("server remux") {
        const auto parsed = ether::parseOriginalPlaybackPlan(mustFixture("playback-start-remux-only.json"));
        CHECK(parsed.error == ether::ContractError::NotOriginalQuality);
        CHECK(parsed.detail.find("server_remux_hls") != std::string::npos);
    }

    SUBCASE("server transcode") {
        const auto parsed = ether::parseOriginalPlaybackPlan(mustFixture("playback-start-transcode-only.json"));
        CHECK(parsed.error == ether::ContractError::NotOriginalQuality);
        CHECK(parsed.detail.find("server_transcode_hls") != std::string::npos);
    }

    SUBCASE("an original delivery still refuses transformations") {
        // A plan that claims original_http but lists an encode is a different
        // route wearing the direct-play label.
        json doc = json::parse(mustFixture("playback-start-transcode-only.json"));
        doc["playback_plan"]["delivery"] = "original_http";
        doc["playback_plan"]["stream"]["url"] = "/api/v2/stream/3f1c8a52-9d4e-4b17-8a61-0c5e2b7d94aa";
        doc["playback_plan"]["stream"]["protocol"] = "http_progressive";
        const auto parsed = ether::parseOriginalPlaybackPlan(doc.dump());
        CHECK(parsed.error == ether::ContractError::NotOriginalQuality);
        CHECK(parsed.detail.find("transformation") != std::string::npos);
    }

    SUBCASE("adaptation unavailable is not a playable plan") {
        const auto parsed = ether::parseOriginalPlaybackPlan(
            R"({"outcome":"adaptation_unavailable","protocol_version":3,"session_id":"s",
                "terminal":{"reason":"no_compatible_route","message":"none","retryable":true}})");
        CHECK(parsed.error == ether::ContractError::NotOriginalQuality);
    }
}

TEST_CASE("ether contract refuses unknown versions and malformed bodies") {
    SUBCASE("playback protocol 2") {
        const auto parsed = ether::parseOriginalPlaybackPlan(mustFixture("playback-start-protocol-2.json"));
        CHECK(parsed.error == ether::ContractError::UnsupportedVersion);
    }

    SUBCASE("unknown capabilities revision") {
        json doc = json::parse(mustFixture("playback-capabilities.json"));
        doc["revision"] = "ether-playback-v4";
        const auto parsed = ether::parsePlaybackCapabilities(doc.dump());
        CHECK(parsed.error == ether::ContractError::UnsupportedVersion);
        CHECK(parsed.detail.find("ether-playback-v4") != std::string::npos);
    }

    SUBCASE("capabilities without original_http") {
        json doc = json::parse(mustFixture("playback-capabilities.json"));
        doc["deliveries"] = {"server_transcode_hls"};
        const auto parsed = ether::parsePlaybackCapabilities(doc.dump());
        CHECK(parsed.error == ether::ContractError::NotOriginalQuality);
    }

    SUBCASE("direct_play_grants must be an object with an integer revision") {
        json doc = json::parse(mustFixture("playback-capabilities.json"));
        doc["features"].push_back("ether_direct_play_grants_v1");
        for (const json& bad : {json("yes"), json(1), json(nullptr), json::array()}) {
            doc["direct_play_grants"] = bad;
            const auto parsed = ether::parsePlaybackCapabilities(doc.dump());
            CHECK(parsed.error == ether::ContractError::WrongType);
            CHECK(parsed.detail.find("direct_play_grants") != std::string::npos);
        }
        doc["direct_play_grants"] = json{{"revision", "1"}};
        CHECK(ether::parsePlaybackCapabilities(doc.dump()).error == ether::ContractError::WrongType);
        doc["direct_play_grants"] = json{{"revision", 1.0}};
        CHECK(ether::parsePlaybackCapabilities(doc.dump()).error == ether::ContractError::WrongType);
        doc["direct_play_grants"] = json::object();
        const auto missing = ether::parsePlaybackCapabilities(doc.dump());
        CHECK(missing.error == ether::ContractError::MissingField);
        CHECK(missing.detail.find("revision") != std::string::npos);
    }

    SUBCASE("malformed JSON") {
        for (const char* body : {"", "{", "not json", "[]", "{\"a\":}", "null"}) {
            CHECK(ether::parseAuthSession(body).error == ether::ContractError::Malformed);
            CHECK(ether::parsePlaybackCapabilities(body).error == ether::ContractError::Malformed);
            CHECK(ether::parseHomeCapabilities(body).error == ether::ContractError::Malformed);
            CHECK(ether::parseHomePage(body).error == ether::ContractError::Malformed);
            CHECK(ether::parseItemDetail(body).error == ether::ContractError::Malformed);
            CHECK(ether::parseOriginalPlaybackPlan(body).error == ether::ContractError::Malformed);
            CHECK(ether::parseProgressAck(body).error == ether::ContractError::Malformed);
            CHECK(ether::parseApiProblem(body).error == ether::ContractError::Malformed);
        }
    }
}

TEST_CASE("ether contract names the field it is missing") {
    SUBCASE("login without tokens") {
        json doc = json::parse(mustFixture("auth-login.json"));
        doc.erase("access_token");
        const auto parsed = ether::parseAuthSession(doc.dump());
        CHECK(parsed.error == ether::ContractError::MissingField);
        CHECK(parsed.detail.find("access_token") != std::string::npos);
    }

    SUBCASE("home card without content_id") {
        json doc = json::parse(mustFixture("home-sections.json"));
        doc["sections"][0]["items"][0].erase("content_id");
        const auto parsed = ether::parseHomePage(doc.dump());
        CHECK(parsed.error == ether::ContractError::MissingField);
        CHECK(parsed.detail.find("content_id") != std::string::npos);
    }

    SUBCASE("detail version without file_id") {
        json doc = json::parse(mustFixture("item-detail.json"));
        doc["versions"][0].erase("file_id");
        const auto parsed = ether::parseItemDetail(doc.dump());
        CHECK(parsed.error == ether::ContractError::MissingField);
        CHECK(parsed.detail.find("file_id") != std::string::npos);
    }

    SUBCASE("plan without a stream") {
        json doc = json::parse(mustFixture("playback-start-original.json"));
        doc["playback_plan"].erase("stream");
        const auto parsed = ether::parseOriginalPlaybackPlan(doc.dump());
        CHECK(parsed.error == ether::ContractError::MissingField);
        CHECK(parsed.detail.find("stream") != std::string::npos);
    }

    SUBCASE("plan without a delivery") {
        json doc = json::parse(mustFixture("playback-start-original.json"));
        doc["playback_plan"].erase("delivery");
        const auto parsed = ether::parseOriginalPlaybackPlan(doc.dump());
        CHECK(parsed.error == ether::ContractError::MissingField);
        CHECK(parsed.detail.find("delivery") != std::string::npos);
    }

    SUBCASE("rendered subtitle without its stream index") {
        json doc = json::parse(mustFixture("playback-start-original.json"));
        doc["playback_plan"]["subtitle"].erase("embedded");
        const auto parsed = ether::parseOriginalPlaybackPlan(doc.dump());
        CHECK(parsed.error == ether::ContractError::MissingField);
        CHECK(parsed.detail.find("embedded.stream_index") != std::string::npos);
    }

    SUBCASE("progress without its sample") {
        json doc = json::parse(mustFixture("progress-applied.json"));
        doc.erase("accepted");
        const auto parsed = ether::parseProgressAck(doc.dump());
        CHECK(parsed.error == ether::ContractError::MissingField);
    }

    SUBCASE("plan without its attempt key") {
        json doc = json::parse(mustFixture("playback-start-original.json"));
        doc["playback_plan"].erase("plan_attempt_key");
        const auto parsed = ether::parseOriginalPlaybackPlan(doc.dump());
        CHECK(parsed.error == ether::ContractError::MissingField);
        CHECK(parsed.detail.find("plan_attempt_key") != std::string::npos);
    }

    SUBCASE("plan without its source") {
        json doc = json::parse(mustFixture("playback-start-original.json"));
        doc["playback_plan"].erase("source");
        const auto parsed = ether::parseOriginalPlaybackPlan(doc.dump());
        CHECK(parsed.error == ether::ContractError::MissingField);
        CHECK(parsed.detail.find("source") != std::string::npos);
    }

    SUBCASE("plan without a selected audio id") {
        json doc = json::parse(mustFixture("playback-start-original.json"));
        doc["playback_plan"]["selected_tracks"]["audio"].erase("id");
        const auto parsed = ether::parseOriginalPlaybackPlan(doc.dump());
        CHECK(parsed.error == ether::ContractError::MissingField);
    }

    SUBCASE("wrong types are not coerced") {
        json doc = json::parse(mustFixture("item-detail.json"));
        doc["versions"][0]["file_id"] = 9001;
        CHECK(ether::parseItemDetail(doc.dump()).error == ether::ContractError::WrongType);

        json caps = json::parse(mustFixture("playback-capabilities.json"));
        caps["allowed"] = "true";
        CHECK(ether::parsePlaybackCapabilities(caps.dump()).error == ether::ContractError::WrongType);
    }
}

TEST_CASE("ether contract negotiates direct-play grant v1 additively") {
    const auto baseDoc = [] {
        json doc = json::parse(mustFixture("playback-capabilities.json"));
        doc["features"].push_back("ether_direct_play_grants_v1");
        doc["direct_play_grants"] = json{{"revision", 1}};
        return doc;
    };

    SUBCASE("all frozen preconditions are present") {
        const auto parsed = ether::parsePlaybackCapabilities(baseDoc().dump());
        REQUIRE(parsed.ok());
        CHECK(parsed.value.directPlayGrantsRevision.has_value());
        CHECK(*parsed.value.directPlayGrantsRevision == 1);
        CHECK(parsed.value.supportsDirectPlayGrants());
    }

    SUBCASE("legacy capabilities without the optional object are unsupported for grants") {
        json doc = json::parse(mustFixture("playback-capabilities.json"));
        doc["features"].push_back("ether_direct_play_grants_v1");
        const auto parsed = ether::parsePlaybackCapabilities(doc.dump());
        REQUIRE(parsed.ok());
        CHECK_FALSE(parsed.value.supportsDirectPlayGrants());
    }

    SUBCASE("feature missing is unsupported") {
        json doc = baseDoc();
        doc["features"] = {"playback_plan_v3"};
        const auto parsed = ether::parsePlaybackCapabilities(doc.dump());
        REQUIRE(parsed.ok());
        CHECK_FALSE(parsed.value.supportsDirectPlayGrants());
    }

    SUBCASE("unknown grant revision parses but is unsupported") {
        json doc = baseDoc();
        doc["direct_play_grants"]["revision"] = 2;
        const auto parsed = ether::parsePlaybackCapabilities(doc.dump());
        REQUIRE(parsed.ok());
        CHECK(*parsed.value.directPlayGrantsRevision == 2);
        CHECK_FALSE(parsed.value.supportsDirectPlayGrants());
    }

    SUBCASE("allowed=false never supports grants") {
        json doc = baseDoc();
        doc["allowed"] = false;
        const auto parsed = ether::parsePlaybackCapabilities(doc.dump());
        REQUIRE(parsed.ok());
        CHECK_FALSE(parsed.value.supportsDirectPlayGrants());
    }

    SUBCASE("missing identity or protocol never supports grants") {
        ether::PlaybackCapabilities caps;
        caps.revision = "ether-playback-v3";
        caps.allowed = true;
        caps.installationId = "install-1";
        caps.protocolVersions = {3};
        caps.features = {"ether_direct_play_grants_v1"};
        caps.directPlayGrantsRevision = 1;
        CHECK(caps.supportsDirectPlayGrants());
        caps.installationId.clear();
        CHECK_FALSE(caps.supportsDirectPlayGrants());
        caps.installationId = "install-1";
        caps.protocolVersions = {2};
        CHECK_FALSE(caps.supportsDirectPlayGrants());
        caps.protocolVersions = {3};
        caps.revision = "ether-playback-v4";
        CHECK_FALSE(caps.supportsDirectPlayGrants());
    }
}

TEST_CASE("ether contract refuses an inconsistent plan document") {
    // Astra 2026-12-13 P0.5: these are invariants of §6.3 itself, so the parser
    // refuses them before the resolver compares anything against a request.
    SUBCASE("a plan_attempt_key that is not the plan's own plan_id") {
        json doc = json::parse(mustFixture("playback-start-original.json"));
        doc["playback_plan"]["plan_attempt_key"] = "another-attempt";
        const auto parsed = ether::parseOriginalPlaybackPlan(doc.dump());
        CHECK(parsed.error == ether::ContractError::Malformed);
        CHECK(parsed.detail.find("plan_attempt_key") != std::string::npos);
    }

    SUBCASE("a negative player start position") {
        json doc = json::parse(mustFixture("playback-start-original.json"));
        doc["playback_plan"]["timeline"]["player_start_seconds"] = -1;
        const auto parsed = ether::parseOriginalPlaybackPlan(doc.dump());
        CHECK(parsed.error == ether::ContractError::WrongType);
        CHECK(parsed.detail.find("player_start_seconds") != std::string::npos);
    }

    SUBCASE("a nested plan protocol 2") {
        json doc = json::parse(mustFixture("playback-start-original.json"));
        doc["playback_plan"]["protocol_version"] = 2;
        const auto parsed = ether::parseOriginalPlaybackPlan(doc.dump());
        CHECK(parsed.error == ether::ContractError::UnsupportedVersion);
        CHECK(parsed.detail.find("not 3") != std::string::npos);
    }

    SUBCASE("a stream url that is not quoted into the refusal") {
        // A signed stream URL must never reach a diagnostic string.
        json doc = json::parse(mustFixture("playback-start-original.json"));
        doc["playback_plan"]["stream"]["url"] = "https://cdn.example/x?token=abc";
        const auto parsed = ether::parseOriginalPlaybackPlan(doc.dump());
        CHECK(parsed.error == ether::ContractError::NotOriginalQuality);
        CHECK(parsed.detail.find("abc") == std::string::npos);
    }
}


TEST_CASE("p0-4 home capabilities parse strictly") {
    const auto parsed = ether::parseHomeCapabilities(
        R"({"state":"available","allowed":true,"section_item_limit_max":100,)"
        R"("row_item_limit_max":80,"include_items_max":4,"collection_rows":true})");
    REQUIRE(parsed.ok());
    CHECK(parsed.value.state == "available");
    CHECK(parsed.value.allowed);
    CHECK(parsed.value.sectionItemLimitMax == 100);
    CHECK(parsed.value.rowItemLimitMax == 80);
    CHECK(parsed.value.includeItemsMax == 4);
    CHECK(parsed.value.collectionRows);

    // Absent optional members read as defaults; a present wrong type refuses.
    const auto empty = ether::parseHomeCapabilities("{}");
    REQUIRE(empty.ok());
    CHECK(empty.value.sectionItemLimitMax == 0);
    CHECK_FALSE(empty.value.allowed);

    CHECK(ether::parseHomeCapabilities(R"({"section_item_limit_max":"100"})").error ==
          ether::ContractError::WrongType);
    CHECK(ether::parseHomeCapabilities(R"({"allowed":"yes"})").error ==
          ether::ContractError::WrongType);
    CHECK(ether::parseHomeCapabilities(R"({"collection_rows":1})").error ==
          ether::ContractError::WrongType);
}

TEST_CASE("p0-5 optional card, section and detail metadata stays strict") {
    SUBCASE("absent optional metadata is accepted with defaults") {
        json home = json::parse(mustFixture("home-sections.json"));
        json& card = home["sections"][0]["items"][0];
        for (const char* field : {"year", "runtime", "genres", "rating_tmdb", "rating_imdb",
                                  "content_rating", "series_id", "series_title", "season_number",
                                  "episode_number", "item_source", "overlay_summary",
                                  "progress_updated_at"})
            card.erase(field);
        const auto parsed = ether::parseHomePage(home.dump());
        REQUIRE(parsed.ok());
        CHECK(parsed.value.sections[0].items[0].year == 0);
        CHECK(parsed.value.sections[0].items[0].runtimeMinutes == 0);
        CHECK(parsed.value.sections[0].items[0].genres.empty());
        CHECK(parsed.value.sections[0].items[0].overlaySummary.empty());
        CHECK_FALSE(parsed.value.sections[0].items[0].inProgress);

        json detail = json::parse(mustFixture("item-detail.json"));
        for (const char* field : {"runtime", "genres", "content_rating", "release_date"})
            detail.erase(field);
        const auto parsedDetail = ether::parseItemDetail(detail.dump());
        REQUIRE(parsedDetail.ok());
        CHECK(parsedDetail.value.runtimeMinutes == 0);
        CHECK(parsedDetail.value.genres.empty());
        CHECK(parsedDetail.value.contentRating.empty());
        CHECK(parsedDetail.value.releaseDate.empty());
    }

    SUBCASE("new optional metadata parses when present") {
        json home = json::parse(mustFixture("home-sections.json"));
        json& card = home["sections"][0]["items"][0];
        card["rating_imdb"] = 7.1;
        card["content_rating"] = "PG-13";
        card["progress_updated_at"] = "2026-12-14T00:00:00Z";
        card["overlay_summary"] = json::array({"4K", "Dolby Vision"});
        home["sections"][0]["has_more"] = true;
        const auto parsed = ether::parseHomePage(home.dump());
        REQUIRE(parsed.ok());
        CHECK(parsed.value.sections[0].totalCount == 2);
        CHECK(parsed.value.sections[0].hasMore);
        CHECK(parsed.value.sections[0].items[0].ratingImdb == doctest::Approx(7.1));
        CHECK(parsed.value.sections[0].items[0].contentRating == "PG-13");
        CHECK(parsed.value.sections[0].items[0].progressUpdatedAt == "2026-12-14T00:00:00Z");
        CHECK(parsed.value.sections[0].items[0].overlaySummary ==
              std::vector<std::string>{"4K", "Dolby Vision"});

        // The object spelling of overlay_summary is accepted too, with every
        // value string-typed.
        card["overlay_summary"] = json{{"resolution", "2160p"}, {"audio", "Atmos"}};
        const auto objectParsed = ether::parseHomePage(home.dump());
        REQUIRE(objectParsed.ok());
        const auto& overlay = objectParsed.value.sections[0].items[0].overlaySummary;
        CHECK(overlay.size() == 2);
        CHECK(std::find(overlay.begin(), overlay.end(), "2160p") != overlay.end());
        CHECK(std::find(overlay.begin(), overlay.end(), "Atmos") != overlay.end());
    }

    SUBCASE("wrong-type optional metadata refuses the document") {
        const json baseHome = json::parse(mustFixture("home-sections.json"));
        const struct {
            const char* name;
            std::function<void(json&)> mutate;
        } homeCases[] = {
            {"year", [](json& d) { d["sections"][0]["items"][0]["year"] = "2019"; }},
            {"runtime", [](json& d) { d["sections"][0]["items"][0]["runtime"] = "138"; }},
            {"genres", [](json& d) { d["sections"][0]["items"][0]["genres"] = "Drama"; }},
            {"genres entry", [](json& d) { d["sections"][0]["items"][0]["genres"] = {1}; }},
            {"rating_tmdb", [](json& d) { d["sections"][0]["items"][0]["rating_tmdb"] = "7.4"; }},
            {"rating_imdb", [](json& d) { d["sections"][0]["items"][0]["rating_imdb"] = true; }},
            {"content_rating", [](json& d) { d["sections"][0]["items"][0]["content_rating"] = 13; }},
            {"series_title", [](json& d) { d["sections"][0]["items"][1]["series_title"] = 5; }},
            {"season_number", [](json& d) { d["sections"][0]["items"][1]["season_number"] = "2"; }},
            {"episode_number", [](json& d) { d["sections"][0]["items"][1]["episode_number"] = 4.5; }},
            {"overlay_summary", [](json& d) { d["sections"][0]["items"][0]["overlay_summary"] = 42; }},
            {"overlay_summary value", [](json& d) {
                 d["sections"][0]["items"][0]["overlay_summary"] = json{{"resolution", 4}};
             }},
            {"progress_updated_at", [](json& d) {
                 d["sections"][0]["items"][0]["progress_updated_at"] = 123;
             }},
            {"total_count", [](json& d) { d["sections"][0]["total_count"] = "2"; }},
            {"has_more", [](json& d) { d["sections"][0]["has_more"] = "false"; }},
            {"user_state", [](json& d) { d["sections"][0]["items"][0]["user_state"] = "bad"; }},
            {"item_source", [](json& d) { d["sections"][0]["items"][0]["item_source"] = 1; }},
        };
        for (const auto& c : homeCases) {
            CAPTURE(c.name);
            json doc = baseHome;
            c.mutate(doc);
            const auto parsed = ether::parseHomePage(doc.dump());
            CHECK(parsed.error == ether::ContractError::WrongType);
        }

        const json baseDetail = json::parse(mustFixture("item-detail.json"));
        const struct {
            const char* name;
            std::function<void(json&)> mutate;
        } detailCases[] = {
            {"detail runtime", [](json& d) { d["runtime"] = "138"; }},
            {"detail genres", [](json& d) { d["genres"] = {true}; }},
            {"detail content_rating", [](json& d) { d["content_rating"] = 13; }},
            {"detail release_date", [](json& d) { d["release_date"] = false; }},
            {"detail user_data", [](json& d) { d["user_data"] = json::array(); }},
            {"detail is_in_progress", [](json& d) { d["user_data"]["is_in_progress"] = "true"; }},
            {"detail position", [](json& d) { d["user_data"]["position_seconds"] = "10"; }},
        };
        for (const auto& c : detailCases) {
            CAPTURE(c.name);
            json doc = baseDetail;
            c.mutate(doc);
            const auto parsed = ether::parseItemDetail(doc.dump());
            CHECK(parsed.error == ether::ContractError::WrongType);
        }
    }
}

TEST_CASE("ether contract parses season pack version metadata and next-episode cards") {
    const std::string versionsJson = R"({
        "items": [
            {
                "file_id": "rel:pack-1",
                "resolution": "1080p",
                "video_codec": "H264",
                "audio_codec": "EAC3",
                "is_pack": true,
                "pack_label": "Season Pack",
                "pack_size_bytes": 42949672960,
                "quality_label": "4K WEB-DL · DD+ Atmos 5.1 · 8.8 GB",
                "release_name": "Show.S03.2160p.WEB-DL.DDP5.1.Atmos",
                "file_name": "Show.S03.1080p.WEB-DL.DDP5.1"
            }
        ]
    })";
    const auto parsedVersions = ether::parseItemVersions(versionsJson);
    REQUIRE(parsedVersions.ok());
    REQUIRE(parsedVersions.value.size() == 1);
    CHECK(parsedVersions.value[0].fileId == "rel:pack-1");
    CHECK(parsedVersions.value[0].isPack);
    CHECK(parsedVersions.value[0].packLabel == "Season Pack");
    CHECK(parsedVersions.value[0].packSizeBytes == 42949672960LL);
    CHECK(parsedVersions.value[0].qualityLabel == "4K WEB-DL · DD+ Atmos 5.1 · 8.8 GB");
    CHECK(parsedVersions.value[0].releaseName == "Show.S03.2160p.WEB-DL.DDP5.1.Atmos");

    const std::string nextJson = R"({
        "content_id": "0000000000000001000e36085bb2c544",
        "title": "Redacted",
        "type": "episode",
        "series_title": "The Mentalist",
        "season_number": 3,
        "episode_number": 20,
        "still_url": "/api/v2/artwork/still"
    })";
    const auto parsedNext = ether::parseTitleCard(nextJson);
    REQUIRE(parsedNext.ok());
    CHECK(parsedNext.value.contentId == "0000000000000001000e36085bb2c544");
    CHECK(parsedNext.value.title == "Redacted");
    CHECK(parsedNext.value.seriesTitle == "The Mentalist");
    CHECK(parsedNext.value.seasonNumber == 3);
    CHECK(parsedNext.value.episodeNumber == 20);
}

TEST_CASE("ether contract parses IMDb, Rotten Tomatoes, MAL, and AniList ratings on cards and details") {
    const std::string cardJson = R"({
        "content_id": "movie:spir-away",
        "title": "Spirited Away",
        "type": "movie",
        "year": 2001,
        "rating_tmdb": 8.5,
        "rating_imdb": 8.6,
        "rating_rt_critic": 96,
        "rating_rt_audience": 96,
        "rating_mal": 8.8,
        "rating_anilist": 86,
        "ratings": [
            {"source": "imdb", "label": "IMDb", "score": 86, "display": "8.6", "scale": 10},
            {"source": "rt_critic", "label": "RT", "score": 96, "display": "96%", "scale": 100},
            {"source": "mal", "label": "MAL", "score": 88, "display": "8.8", "scale": 10}
        ]
    })";
    const auto parsedCard = ether::parseTitleCard(cardJson);
    REQUIRE(parsedCard.ok());
    CHECK(parsedCard.value.ratingTmdb == doctest::Approx(8.5));
    CHECK(parsedCard.value.ratingImdb == doctest::Approx(8.6));
    CHECK(parsedCard.value.ratingRtCritic == 96);
    CHECK(parsedCard.value.ratingRtAudience == 96);
    CHECK(parsedCard.value.ratingMal == doctest::Approx(8.8));
    CHECK(parsedCard.value.ratingAnilist == 86);
    REQUIRE(parsedCard.value.ratings.size() == 3);
    CHECK(parsedCard.value.ratings[0].source == "imdb");
    CHECK(parsedCard.value.ratings[0].display == "8.6");
    CHECK(parsedCard.value.ratings[1].source == "rt_critic");
    CHECK(parsedCard.value.ratings[1].score == 96);
    CHECK(parsedCard.value.ratings[2].source == "mal");
    CHECK(parsedCard.value.ratings[2].display == "8.8");

    const std::string detailJson = R"({
        "content_id": "movie:spir-away",
        "title": "Spirited Away",
        "type": "movie",
        "year": 2001,
        "rating_tmdb": 8.5,
        "rating_imdb": 8.6,
        "rating_rt_critic": 96,
        "rating_rt_audience": 96,
        "rating_mal": 8.8,
        "versions": [],
        "ratings": [
            {"source": "imdb", "label": "IMDb", "score": 86, "display": "8.6", "scale": 10},
            {"source": "rt_critic", "label": "RT", "score": 96, "display": "96%", "scale": 100},
            {"source": "mal", "label": "MAL", "score": 88, "display": "8.8", "scale": 10}
        ]
    })";
    const auto parsedDetail = ether::parseItemDetail(detailJson);
    REQUIRE(parsedDetail.ok());
    CHECK(parsedDetail.value.ratingImdb == doctest::Approx(8.6));
    CHECK(parsedDetail.value.ratingRtCritic == 96);
    CHECK(parsedDetail.value.ratingRtAudience == 96);
    CHECK(parsedDetail.value.ratingMal == doctest::Approx(8.8));
    REQUIRE(parsedDetail.value.ratings.size() == 3);
    CHECK(parsedDetail.value.ratings[2].source == "mal");
}

TEST_CASE("ether contract parses logo_url and marker_segments on item detail") {
    const std::string detailJson = R"({
        "content_id": "ep:01",
        "title": "Pilot",
        "type": "episode",
        "logo_url": "/api/v2/images/logo-token",
        "versions": [],
        "marker_segments": [
            {"kind": "recap", "start_seconds": 0.0, "end_seconds": 28.5},
            {"kind": "intro", "start_seconds": 95.0, "end_seconds": 175.0},
            {"kind": "credits", "start_seconds": 2400.0, "end_seconds": 2520.0},
            {"kind": "intro", "start_seconds": 50.0, "end_seconds": 40.0},
            {"kind": "unknown", "start_seconds": 10.0, "end_seconds": 30.0}
        ]
    })";
    const auto parsed = ether::parseItemDetail(detailJson);
    REQUIRE(parsed.ok());
    CHECK(parsed.value.logoUrl == "/api/v2/images/logo-token");
    REQUIRE(parsed.value.markers.size() == 3);
    CHECK(parsed.value.markers[0].kind == "recap");
    CHECK(parsed.value.markers[0].endSeconds == doctest::Approx(28.5));
    CHECK(parsed.value.markers[1].kind == "intro");
    CHECK(parsed.value.markers[1].startSeconds == doctest::Approx(95.0));
    CHECK(parsed.value.markers[2].kind == "credits");
    CHECK(parsed.value.markers[2].startSeconds == doctest::Approx(2400.0));
}
