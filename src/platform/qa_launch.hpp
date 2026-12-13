#pragma once

#include <string>

namespace platform {

enum class LaunchMode { Production, Qa };

// Launch policy for the staged qualification harness (the M1 spike modes).
// `stagingDir` is where staged media and app state live: the app dir when it
// accepts writes, else a per-uid /tmp dir (an installed app dir is root-owned).
// Every other field is filled only when the app-dir gate validated; a normal
// launch keeps the untouched defaults and reports why qualification was not
// used in `refusal` (empty for an ordinary launch with nothing staged).
struct LaunchDecision {
    LaunchMode mode = LaunchMode::Production;
    std::string stagingDir;
    std::string scenario = "retain"; // validated spike.mode value
    std::string rangeUrl;            // scenario "range" only
    std::string fixturePath;         // staged fixture.mkv ("" for "range")
    std::string identityPath;        // staged spike.identity.json that exists, else ""
    std::string refusal;             // why qualification was refused, for /state
};

// `qaEnv` is SILO_QA: "0"/"off"/"false"/"production" vetoes qualification even
// behind a valid gate. The gate file (appDir/spike.enabled) is the only trust
// root: spike.mode, spike.url, the fixture and the identity descriptor are
// consulted only once it validates. A gate is trusted when it is a regular,
// non-world-writable file inside a non-world-writable app dir, owned by root
// (a non-root launcher also accepts its own uid, since only root can install
// root-owned files). A staged spike.enabled outside the app dir never counts.
LaunchDecision decideLaunch(const std::string& appDir, const std::string& qaEnv);

} // namespace platform
