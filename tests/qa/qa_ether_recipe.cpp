#include <doctest.h>

#include <fstream>
#include <nlohmann/json.hpp>

#include "ether/contract.hpp"

/// Choose the 2160p original on Ether. A server labels the response original
/// but describes a 1080p delivery in the recipe for that same file.
TEST_CASE("QA Ether cannot classify a smaller delivered picture as original quality") {
    std::ifstream file(SILO_FIXTURE_DIR "/ether/playback-start-original.json");
    REQUIRE(file.good());
    auto doc = nlohmann::json::parse(file);
    REQUIRE(ether::parseOriginalPlaybackPlan(doc.dump()).ok());
    auto& plan = doc.at("playback_plan");
    const auto& source = plan.at("source");
    REQUIRE(source.at("width") == 3840);
    REQUIRE(source.at("height") == 2160);
    auto& recipe = plan.at("effective_recipe");
    recipe.at("width") = 1920;
    recipe.at("height") = 1080;
    const auto parsed = ether::parseOriginalPlaybackPlan(doc.dump());
    CAPTURE(parsed.value.delivery);
    CAPTURE(ether::contractErrorName(parsed.error));
    CHECK_FALSE(parsed.ok());
}
