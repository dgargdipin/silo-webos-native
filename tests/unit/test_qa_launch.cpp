#include <doctest.h>

#include <sys/stat.h>
#include <unistd.h>

#include <filesystem>
#include <fstream>
#include <string>

#include "platform/qa_launch.hpp"

namespace {

struct TempDir {
    std::filesystem::path path;
    TempDir() {
        static int counter = 0;
        path = std::filesystem::temp_directory_path() /
               ("silo-qa-" + std::to_string(::getpid()) + "-" + std::to_string(++counter));
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
        std::filesystem::create_directories(path, ec);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::permissions(path, std::filesystem::perms::owner_all,
                                     std::filesystem::perm_options::replace, ec);
        std::filesystem::remove_all(path, ec);
    }
};

void writeFile(const std::filesystem::path& path, const std::string& content) {
    std::ofstream out(path, std::ios::binary);
    REQUIRE(out);
    out << content;
}

void chmodDir(const std::filesystem::path& path, std::filesystem::perms perms) {
    std::error_code ec;
    std::filesystem::permissions(path, perms, std::filesystem::perm_options::replace, ec);
    REQUIRE(!ec);
}

// A writable, non-world-writable app dir (0755): the trusted install shape.
std::filesystem::path trustedAppDir(const TempDir& tmp) {
    const std::filesystem::path app = tmp.path / "app";
    std::filesystem::create_directories(app);
    chmodDir(app, std::filesystem::perms::owner_all | std::filesystem::perms::group_read |
                      std::filesystem::perms::others_read);
    return app;
}

} // namespace

TEST_CASE("m3 qa launch: staged configuration in a world-writable dir without a gate stays production") {
    TempDir tmp;
    const std::filesystem::path app = tmp.path / "app";
    std::filesystem::create_directories(app);
    chmodDir(app, std::filesystem::perms::all); // stale QA staging dir, anyone can write
    writeFile(app / "spike.mode", "range");
    writeFile(app / "spike.url", "http://127.0.0.1:9/stale.mkv");
    writeFile(app / "spike.identity.json", R"({"runId":"stale"})");
    writeFile(app / "fixture.mkv", "stale media");

    const platform::LaunchDecision d = platform::decideLaunch(app.string(), "");
    CHECK(d.mode == platform::LaunchMode::Production);
    CHECK(d.scenario == "retain");
    CHECK(d.rangeUrl.empty());
    CHECK(d.identityPath.empty());
    CHECK(d.fixturePath.empty());
    CHECK(d.refusal.find("no qa gate") != std::string::npos);
}

TEST_CASE("m3 qa launch: a gate staged outside the app dir never activates") {
    TempDir tmp;
    const std::filesystem::path readOnly = tmp.path / "readonly";
    std::filesystem::create_directories(readOnly);
    chmodDir(readOnly, std::filesystem::perms::owner_read | std::filesystem::perms::owner_exec);

    // The /tmp staging dir the launcher would use for a read-only app dir.
    const std::filesystem::path staging = "/tmp/silo-" + std::to_string(::getuid());
    std::error_code ec;
    std::filesystem::create_directories(staging, ec);
    writeFile(staging / "spike.enabled", "");
    writeFile(staging / "fixture.mkv", "staged media");

    const platform::LaunchDecision d = platform::decideLaunch(readOnly.string(), "");
    CHECK(d.mode == platform::LaunchMode::Production);
    CHECK(d.scenario == "retain");
    CHECK(d.fixturePath.empty());
    CHECK(d.refusal.find("no qa gate") != std::string::npos);

    std::filesystem::remove(staging / "spike.enabled", ec);
    std::filesystem::remove(staging / "fixture.mkv", ec);
}

TEST_CASE("m3 qa launch: a trusted gate selects the staged configuration") {
    TempDir tmp;
    const std::filesystem::path app = trustedAppDir(tmp);
    writeFile(app / "spike.enabled", "");
    writeFile(app / "spike.mode", "switch\n");
    writeFile(app / "fixture.mkv", "staged media");
    writeFile(app / "spike.identity.json", R"({"runId":"run-1"})");

    const platform::LaunchDecision d = platform::decideLaunch(app.string(), "");
    REQUIRE(d.mode == platform::LaunchMode::Qa);
    CHECK(d.refusal.empty());
    CHECK(d.stagingDir == app.string());
    CHECK(d.scenario == "switch");
    CHECK(d.rangeUrl.empty());
    CHECK(d.fixturePath == (app / "fixture.mkv").string());
    CHECK(d.identityPath == (app / "spike.identity.json").string());
}

TEST_CASE("m3 qa launch: a valid gate without a fixture is refused") {
    TempDir tmp;
    const std::filesystem::path app = trustedAppDir(tmp);
    writeFile(app / "spike.enabled", "");

    const platform::LaunchDecision d = platform::decideLaunch(app.string(), "");
    CHECK(d.mode == platform::LaunchMode::Production);
    CHECK(d.fixturePath.empty());
    CHECK(d.refusal.find("fixture") != std::string::npos);
}

TEST_CASE("m3 qa launch: an unknown scenario is refused instead of defaulting") {
    TempDir tmp;
    const std::filesystem::path app = trustedAppDir(tmp);
    writeFile(app / "spike.enabled", "");
    writeFile(app / "fixture.mkv", "staged media");
    writeFile(app / "spike.mode", "made-up-mode");

    const platform::LaunchDecision d = platform::decideLaunch(app.string(), "");
    CHECK(d.mode == platform::LaunchMode::Production);
    CHECK(d.scenario == "retain");
    CHECK(d.refusal.find("unknown qa scenario") != std::string::npos);
}

TEST_CASE("m3 qa launch: a symlinked gate is refused") {
    TempDir tmp;
    const std::filesystem::path app = trustedAppDir(tmp);
    writeFile(tmp.path / "planted-gate", "");
    std::filesystem::create_symlink(tmp.path / "planted-gate", app / "spike.enabled");
    writeFile(app / "fixture.mkv", "staged media");

    const platform::LaunchDecision d = platform::decideLaunch(app.string(), "");
    CHECK(d.mode == platform::LaunchMode::Production);
    CHECK(d.refusal.find("symlink") != std::string::npos);
}

TEST_CASE("m3 qa launch: a gate in a world-writable app dir is refused") {
    TempDir tmp;
    const std::filesystem::path app = tmp.path / "app";
    std::filesystem::create_directories(app);
    writeFile(app / "spike.enabled", "");
    writeFile(app / "fixture.mkv", "staged media");
    chmodDir(app, std::filesystem::perms::all);

    const platform::LaunchDecision d = platform::decideLaunch(app.string(), "");
    CHECK(d.mode == platform::LaunchMode::Production);
    CHECK(d.refusal.find("world-writable") != std::string::npos);
}

TEST_CASE("m3 qa launch: an absent app dir stays production") {
    TempDir tmp;
    const platform::LaunchDecision d = platform::decideLaunch((tmp.path / "missing").string(), "");
    CHECK(d.mode == platform::LaunchMode::Production);
    CHECK(d.refusal.empty());
    CHECK(d.stagingDir.rfind("/tmp/silo-" + std::to_string(::getuid()), 0) == 0);
}

TEST_CASE("m3 qa launch: SILO_QA vetoes a valid gate and cannot grant one") {
    TempDir tmp;
    const std::filesystem::path app = trustedAppDir(tmp);
    writeFile(app / "spike.enabled", "");
    writeFile(app / "fixture.mkv", "staged media");

    const platform::LaunchDecision vetoed = platform::decideLaunch(app.string(), "0");
    CHECK(vetoed.mode == platform::LaunchMode::Production);
    CHECK(vetoed.fixturePath.empty());
    CHECK(vetoed.refusal.find("SILO_QA") != std::string::npos);

    const platform::LaunchDecision requested = platform::decideLaunch(app.string(), "1");
    CHECK(requested.mode == platform::LaunchMode::Qa);

    TempDir bare;
    const std::filesystem::path bareApp = trustedAppDir(bare);
    const platform::LaunchDecision granted = platform::decideLaunch(bareApp.string(), "1");
    CHECK(granted.mode == platform::LaunchMode::Production);
    CHECK(granted.refusal.find("no qa gate") != std::string::npos);
}

TEST_CASE("m3 qa launch: range mode needs spike.url and no fixture") {
    TempDir tmp;
    const std::filesystem::path app = trustedAppDir(tmp);
    writeFile(app / "spike.enabled", "");
    writeFile(app / "spike.mode", "range");

    const platform::LaunchDecision missing = platform::decideLaunch(app.string(), "");
    CHECK(missing.mode == platform::LaunchMode::Production);
    CHECK(missing.refusal.find("spike.url") != std::string::npos);

    writeFile(app / "spike.url", "http://127.0.0.1:9/stream.mkv\n");
    const platform::LaunchDecision d = platform::decideLaunch(app.string(), "");
    REQUIRE(d.mode == platform::LaunchMode::Qa);
    CHECK(d.scenario == "range");
    CHECK(d.rangeUrl == "http://127.0.0.1:9/stream.mkv");
    CHECK(d.fixturePath.empty());
}
