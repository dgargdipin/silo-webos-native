#include "platform/qa_launch.hpp"

#include <sys/stat.h>
#include <unistd.h>

#include <fstream>
#include <string>

namespace platform {
namespace {

constexpr const char* kGateFile = "spike.enabled";
constexpr const char* kModeFile = "spike.mode";
constexpr const char* kUrlFile = "spike.url";
constexpr const char* kIdentityFile = "spike.identity.json";
constexpr const char* kFixtureFile = "fixture.mkv";

// Scenarios the spike harness implements. Anything else is a launcher error
// reported as a refusal, never a quiet fallback to "retain".
constexpr const char* kScenarios[] = {"retain", "overwrite", "pressure", "switch", "seek", "hdr",
                                      "range", "subs", "transcode", "vfirst", "noaudio",
                                      "declonly", "lateaudio"};

bool knownScenario(const std::string& mode) {
    for (const char* name : kScenarios)
        if (mode == name) return true;
    return false;
}

bool qaVetoed(const std::string& qaEnv) {
    return qaEnv == "0" || qaEnv == "off" || qaEnv == "false" || qaEnv == "production";
}

std::string readLine(const std::string& path) {
    std::ifstream in(path);
    std::string line;
    if (!(in && std::getline(in, line))) return {};
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n' || line.back() == ' '))
        line.pop_back();
    return line;
}

// lstat, so a symlink is reported as a symlink and never as its target.
bool lstatPath(const std::string& path, struct stat& st) {
    return ::lstat(path.c_str(), &st) == 0;
}

bool regularFile(const std::string& path) {
    struct stat st {};
    return !path.empty() && lstatPath(path, st) && S_ISREG(st.st_mode);
}

bool anyStagedFile(const std::string& stagingDir) {
    for (const char* name : {kGateFile, kModeFile, kUrlFile, kIdentityFile, kFixtureFile}) {
        struct stat st {};
        if (lstatPath(stagingDir + "/" + name, st)) return true;
    }
    return false;
}

// "" when `gate` (the lstat of gatePath) is a trusted QA gate, else the reason.
std::string gateRefusal(const std::string& appDir, const std::string& gatePath,
                        const struct stat& gate) {
    if (S_ISLNK(gate.st_mode)) return gatePath + " is a symlink";
    if (!S_ISREG(gate.st_mode)) return gatePath + " is not a regular file";
    if (gate.st_mode & S_IWOTH) return gatePath + " is world-writable";
    struct stat dir {};
    if (!lstatPath(appDir, dir) || !S_ISDIR(dir.st_mode)) return appDir + " is not a directory";
    // Anyone who can write the app dir can plant a gate in it.
    if (dir.st_mode & S_IWOTH) return appDir + " is world-writable";
    const uid_t self = ::geteuid();
    const bool trustedOwner =
        self == 0 ? gate.st_uid == 0 : (gate.st_uid == 0 || gate.st_uid == self);
    if (!trustedOwner) return gatePath + " is owned by uid " + std::to_string(gate.st_uid);
    return {};
}

} // namespace

LaunchDecision decideLaunch(const std::string& appDir, const std::string& qaEnv) {
    LaunchDecision d;
    const bool appWritable = ::access(appDir.c_str(), W_OK) == 0;
    d.stagingDir = appWritable ? appDir : "/tmp/silo-" + std::to_string(::getuid());

    const std::string gatePath = appDir + "/" + kGateFile;
    struct stat gate {};
    if (!lstatPath(gatePath, gate)) {
        // No gate: staged files (a stale QA dir, or a spike.enabled that only
        // exists in the staging dir) stay inert, but the refusal is reported
        // so a qualification run cannot look green while playing production.
        if (!qaEnv.empty() && !qaVetoed(qaEnv))
            d.refusal = "SILO_QA is set but there is no qa gate: " + gatePath;
        else if (anyStagedFile(d.stagingDir))
            d.refusal = "staged qa configuration ignored (no qa gate): " + gatePath;
        return d;
    }
    if (const std::string refused = gateRefusal(appDir, gatePath, gate); !refused.empty()) {
        d.refusal = "qa gate refused: " + refused;
        return d;
    }
    if (qaVetoed(qaEnv)) {
        d.refusal = "qa disabled by SILO_QA=" + qaEnv;
        return d;
    }

    // Trusted gate: staged configuration now applies.
    d.fixturePath = d.stagingDir + "/" + kFixtureFile;
    const std::string mode = readLine(d.stagingDir + "/" + kModeFile);
    if (!mode.empty()) {
        if (!knownScenario(mode)) {
            d.refusal = "unknown qa scenario: " + mode;
            d.fixturePath.clear();
            return d;
        }
        d.scenario = mode;
    }
    if (d.scenario == "range") {
        d.rangeUrl = readLine(d.stagingDir + "/" + kUrlFile);
        d.fixturePath.clear(); // range opens spike.url; no fixture bytes exist
        if (d.rangeUrl.empty()) {
            d.refusal = "qa scenario range without spike.url";
            return d;
        }
    } else if (!regularFile(d.fixturePath)) {
        d.refusal = "qa fixture missing or not a regular file: " + d.fixturePath;
        d.fixturePath.clear();
        return d;
    }
    for (const std::string& path : {d.stagingDir + "/" + kIdentityFile,
                                    appDir + "/" + kIdentityFile}) {
        if (regularFile(path)) {
            d.identityPath = path;
            break;
        }
    }
    d.mode = LaunchMode::Qa;
    return d;
}

} // namespace platform
