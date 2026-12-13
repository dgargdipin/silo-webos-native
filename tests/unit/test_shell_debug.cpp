#include <doctest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>

#include <httplib/httplib.h>
#include <linux/input.h>
#include <nlohmann/json.hpp>

#include "platform/remote_input.hpp"
#include "platform/shell_runtime.hpp"

using namespace std::chrono_literals;
using nlohmann::json;

namespace {

debugapi::Config testConfig() {
    debugapi::Config cfg;
    cfg.enabled = true;
    cfg.token = "t";
    cfg.port = 0; // ephemeral
    return cfg;
}

const json& byId(const json& elements, const std::string& id) {
    static const json missing = json();
    for (const auto& e : elements)
        if (e["id"] == id) return e;
    return missing;
}

} // namespace

TEST_CASE("m2 debug publishes a complete shell tree") {
    const ui::FrameTime t0{};
    platform::ShellRuntime rt(t0);
    debugapi::Server srv;
    srv.publishState(rt.snapshot(0, 0));
    REQUIRE(srv.start(testConfig()));
    httplib::Client cli("127.0.0.1", srv.port());
    cli.set_default_headers({{"Authorization", "Bearer t"}});

    auto res = cli.Get("/state");
    REQUIRE(res);
    const json j = json::parse(res->body);
    CHECK(j["route"] == "shell");
    CHECK(j["focusedElement"] == "shell-one");
    // Preorder with reconstructible parent references.
    const json& els = j["elements"];
    REQUIRE(!els.empty());
    CHECK(els[0]["id"] == "shell-root");
    CHECK(els[0]["parentId"].is_null());
    CHECK(els[0]["rect"] == json{{"x", 0}, {"y", 0}, {"w", 1920}, {"h", 1080}});
    CHECK(byId(els, "shell-title")["parentId"] == "shell-root");
    CHECK(byId(els, "shell-row-a")["parentId"] == "shell-root");
    CHECK(byId(els, "shell-one")["parentId"] == "shell-row-a");
    CHECK(byId(els, "shell-two")["parentId"] == "shell-row-a");
    CHECK(byId(els, "shell-three")["parentId"] == "shell-row-b");
    CHECK(byId(els, "shell-status")["parentId"] == "shell-root");
    CHECK(byId(els, "shell-one")["type"] == "button");
    CHECK(byId(els, "shell-title")["type"] == "label");
    CHECK(byId(els, "shell-one")["rect"] == json{{"x", 88}, {"y", 144}, {"w", 192}, {"h", 72}});
    CHECK(byId(els, "shell-one")["visible"] == true);

    // Idle player snapshot: zero counters, null path/track selections.
    CHECK(j["player"]["subtitleInventory"].empty());
    CHECK(j["player"]["servedPath"].is_null());
    CHECK(j["player"]["cueCounts"] == json{{"packets", 0}, {"decoded", 0}, {"bitmapBuffered", 0}});
    CHECK(j["player"]["cue"]["visible"] == false);
    CHECK(j["player"]["trackStates"]["audioStreamIndex"].is_null());
    CHECK(j["player"]["trackStates"]["subtitleStreamIndex"].is_null());

    // Nonempty diagnostics flow into the same player object.
    platform::PlayerDiagnostics diag;
    diag.subtitleInventory = {{2, "ass"}};
    diag.servedPath = platform::SubtitlePath::EmbeddedText;
    diag.packets = 5;
    diag.decoded = 3;
    diag.bitmapBuffered = 1;
    diag.cueVisible = true;
    diag.cueRect = ui::Rect{10, 20, 30, 40};
    diag.cuePtsNs = 42;
    diag.audioStreamIndex = 1;
    diag.subtitleStreamIndex = 2;
    rt.setPlayerDiagnostics(diag);
    player::PipelineStats stats;
    stats.frameReady = 7;
    rt.setPipelineStats(stats);
    srv.publishState(rt.snapshot(3, 1));
    res = cli.Get("/state");
    REQUIRE(res);
    const json j2 = json::parse(res->body);
    CHECK(j2["frames"] == 3);
    CHECK(j2["presentErrors"] == 1);
    CHECK(j2["player"]["frameReady"] == 7);
    CHECK(j2["player"]["subtitleInventory"][0]["streamIndex"] == 2);
    CHECK(j2["player"]["subtitleInventory"][0]["codec"] == "ass");
    CHECK(j2["player"]["servedPath"] == "embedded-text");
    CHECK(j2["player"]["cueCounts"]["packets"] == 5);
    CHECK(j2["player"]["cue"]["visible"] == true);
    CHECK(j2["player"]["cue"]["ptsNs"] == 42);
    CHECK(j2["player"]["trackStates"]["audioStreamIndex"] == 1);
    CHECK(j2["player"]["trackStates"]["subtitleStreamIndex"] == 2);

    // Hidden-node projection and log truncation (last 50, oldest first).
    debugapi::State hidden;
    hidden.elements = {{"button", "hidden", "x", 0, 0, 10, 10, false, std::nullopt},
                       {"button", "shown", "y", 0, 0, 10, 10, true, std::string("hidden")}};
    srv.publishState(hidden);
    for (int i = 0; i < 60; ++i) srv.logLine("line" + std::to_string(i));
    res = cli.Get("/state");
    REQUIRE(res);
    const json j3 = json::parse(res->body);
    CHECK(byId(j3["elements"], "hidden")["visible"] == false);
    CHECK(byId(j3["elements"], "shown")["parentId"] == "hidden");
    REQUIRE(j3["log"].size() == 50);
    CHECK(j3["log"][0] == "line10");
    CHECK(j3["log"].back() == "line59");
    srv.stop();
}

TEST_CASE("m2 debug keys share the physical handler") {
    const ui::FrameTime t0{};
    platform::ShellRuntime rt(t0);
    debugapi::Server srv;
    srv.publishState(rt.snapshot(0, 0));
    srv.setKeyHandler([&](ui::RemoteKey k) { return rt.enqueue(k); });
    REQUIRE(srv.start(testConfig()));
    httplib::Client cli("127.0.0.1", srv.port());
    cli.set_default_headers({{"Authorization", "Bearer t"}});

    auto res = cli.Post("/input", R"({"key":"right"})", "application/json");
    REQUIRE(res);
    CHECK(res->status == 200);
    CHECK(json::parse(res->body) == json{{"ok", true}, {"key", "right"}});
    CHECK(rt.shell().focusedId() == "shell-one"); // queued, not yet stepped
    rt.step(t0);
    CHECK(rt.shell().focusedId() == "shell-two");
    res = cli.Post("/input", R"({"key":"enter"})", "application/json");
    REQUIRE(res);
    rt.step(t0);
    CHECK(ui::findElement(rt.shell().root(), "shell-status")->text == "Enter Two");

    // Physical path: evdev codes -> same semantic keys -> same shell result.
    platform::ShellRuntime rt2(t0);
    platform::RemoteInput physical;
    auto right = physical.onKey(KEY_RIGHT, true, t0);
    REQUIRE(right.has_value());
    CHECK(rt2.enqueue(*right));
    rt2.step(t0);
    CHECK(rt2.shell().focusedId() == "shell-two");
    CHECK_FALSE(physical.onKey(KEY_OK, true, t0).has_value()); // down tracked
    CHECK_FALSE(physical.onKey(KEY_OK, true, t0).has_value()); // duplicate down
    auto ok499 = physical.onKey(KEY_OK, false, t0 + 499ms);
    REQUIRE(ok499.has_value());
    CHECK(*ok499 == ui::RemoteKey::Enter);
    CHECK_FALSE(physical.onKey(KEY_OK, true, t0).has_value());
    auto ok500 = physical.onKey(KEY_OK, false, t0 + 500ms);
    REQUIRE(ok500.has_value());
    CHECK(*ok500 == ui::RemoteKey::LongPress);
    // reset during a hold swallows the release
    CHECK_FALSE(physical.onKey(KEY_OK, true, t0).has_value());
    physical.reset();
    CHECK_FALSE(physical.onKey(KEY_OK, false, t0 + 900ms).has_value());
    // unknown code -> no action
    CHECK_FALSE(physical.onKey(0xFFFF, true, t0).has_value());
    srv.stop();
}

TEST_CASE("m2 debug input is bounded") {
    const ui::FrameTime t0{};
    platform::ShellRuntime rt(t0);
    debugapi::Server srv;
    srv.publishState(rt.snapshot(0, 0));
    srv.setKeyHandler([&](ui::RemoteKey k) { return rt.enqueue(k); });
    REQUIRE(srv.start(testConfig()));
    httplib::Client cli("127.0.0.1", srv.port());
    cli.set_default_headers({{"Authorization", "Bearer t"}});

    for (std::size_t i = 0; i < platform::ShellRuntime::kMaxQueued; ++i)
        REQUIRE(rt.enqueue(ui::RemoteKey::Right));
    auto res = cli.Post("/input", R"({"key":"right"})", "application/json");
    REQUIRE(res);
    CHECK(res->status == 503); // full queue is surfaced, not dropped silently
    // Drains in bounded per-frame batches (kMaxCommandsPerFrame each).
    for (int i = 0; i < 8; ++i) rt.step(t0);
    res = cli.Post("/input", R"({"key":"enter"})", "application/json");
    REQUIRE(res);
    CHECK(res->status == 200);
    // FIFO: 64 rights then enter; focus clamps at the last edge.
    for (int i = 0; i < 8; ++i) rt.step(t0);
    CHECK(ui::findElement(rt.shell().root(), "shell-status")->text == "Enter Two");
    srv.stop();
}

TEST_CASE("m3 runtime routes between shell and sources and hands off open requests") {
    namespace fs = std::filesystem;
    const fs::path mediaPath = fs::temp_directory_path() / "silo-route-media.mkv";
    std::ofstream(mediaPath) << "x";
    const fs::path sourcesPath = fs::temp_directory_path() / "silo-route-sources.json";
    {
        media::SourcesModel model;
        std::string error;
        REQUIRE(model.add(mediaPath.string(), error));
        REQUIRE(model.add("http://host/b.mkv", error));
        REQUIRE(model.save(sourcesPath.string(), error));
    }
    const ui::FrameTime t0{};
    platform::ShellRuntime rt(t0, sourcesPath.string());
    CHECK(rt.route() == "sources");
    CHECK(rt.focusedId() == "source-0");
    CHECK(ui::findElement(rt.root(), "sources-title") != nullptr);
    {
        const auto st = rt.snapshot(0, 0);
        CHECK(st.route == "sources");
        CHECK(st.focusedElement == "source-0");
    }
    REQUIRE(rt.enqueue(ui::RemoteKey::Down));
    rt.step(t0);
    CHECK(rt.focusedId() == "source-1");
    REQUIRE(rt.enqueue(ui::RemoteKey::Enter));
    rt.step(t0);
    const auto open = rt.takePendingOpen();
    REQUIRE(open.has_value());
    CHECK(open->uri == "http://host/b.mkv");
    CHECK_FALSE(rt.takePendingOpen().has_value()); // consumed once
    REQUIRE(rt.enqueue(ui::RemoteKey::Back));
    rt.step(t0);
    CHECK(rt.route() == "shell");
    CHECK(rt.focusedId() == "shell-one");
    CHECK(ui::findElement(rt.root(), "shell-title") != nullptr);

    // Empty sources list: honest empty state, Enter opens nothing.
    const fs::path emptyPath = fs::temp_directory_path() / "silo-route-empty.json";
    std::ofstream(emptyPath) << "{\"version\":1,\"sources\":[],\"selected\":-1}";
    platform::ShellRuntime emptyRt(t0, emptyPath.string());
    CHECK(emptyRt.route() == "sources");
    CHECK(emptyRt.focusedId().empty());
    REQUIRE(emptyRt.enqueue(ui::RemoteKey::Enter));
    emptyRt.step(t0);
    CHECK_FALSE(emptyRt.takePendingOpen().has_value());

    std::error_code ec;
    fs::remove(mediaPath, ec);
    fs::remove(sourcesPath, ec);
    fs::remove(emptyPath, ec);
}

TEST_CASE("m3 runtime adds and removes sources, persisting them") {
    namespace fs = std::filesystem;
    const fs::path mediaPath = fs::temp_directory_path() / "silo-add-media.mkv";
    std::ofstream(mediaPath) << "x";
    const fs::path sourcesPath = fs::temp_directory_path() / "silo-add-sources.json";
    {
        std::error_code ec;
        fs::remove(sourcesPath, ec);
    }
    const ui::FrameTime t0{};
    {
        platform::ShellRuntime rt(t0, sourcesPath.string());
        CHECK(rt.focusedId().empty());
        std::string error;
        REQUIRE(rt.addSource(mediaPath.string(), error));
        CHECK(rt.focusedId() == "source-0");
        CHECK(rt.addSource(mediaPath.string(), error) == false); // duplicate refused
        CHECK(rt.addSource("smb://nas/x.mkv", error) == false);   // unsupported scheme
        REQUIRE(rt.addSource("http://host/b.mkv", error));
        REQUIRE(rt.removeSource("http://host/b.mkv"));
        CHECK(rt.removeSource("http://host/b.mkv") == false);
    }
    // Survives a restart: the JSON file holds the remaining source.
    platform::ShellRuntime reloaded(t0, sourcesPath.string());
    CHECK(reloaded.focusedId() == "source-0");
    CHECK(ui::findElement(reloaded.root(), "source-1") == nullptr);
    std::error_code ec;
    fs::remove(mediaPath, ec);
    fs::remove(sourcesPath, ec);
}

TEST_CASE("m3 source commands are admitted, applied on the frame thread and pollable") {
    namespace fs = std::filesystem;
    const fs::path mediaPath = fs::temp_directory_path() / "silo-cmd-media.mkv";
    std::ofstream(mediaPath) << "x";
    const fs::path sourcesPath = fs::temp_directory_path() / "silo-cmd-sources.json";
    {
        std::error_code ec;
        fs::remove(sourcesPath, ec);
    }
    const ui::FrameTime t0{};
    platform::ShellRuntime rt(t0, sourcesPath.string());

    std::string error;
    const std::uint64_t addId =
        rt.submit(platform::ShellRuntime::CommandOp::AddSource, ui::RemoteKey::Enter,
                  mediaPath.string(), error);
    REQUIRE(addId != 0);
    CHECK(ui::findElement(rt.root(), "sources-empty") != nullptr); // not applied yet
    rt.step(t0);
    CHECK(ui::findElement(rt.root(), "source-0") != nullptr);
    std::uint64_t generation = 0;
    CHECK(rt.completion(addId, error, generation) ==
          platform::ShellRuntime::CommandResult::State::Applied);
    CHECK(fs::exists(sourcesPath)); // durable before reporting applied

    // A rejected command carries the reason, never a silent success.
    const std::uint64_t badId =
        rt.submit(platform::ShellRuntime::CommandOp::AddSource, ui::RemoteKey::Enter,
                  "smb://nas/x.mkv", error);
    REQUIRE(badId != 0);
    rt.step(t0);
    CHECK(rt.completion(badId, error, generation) ==
          platform::ShellRuntime::CommandResult::State::Rejected);
    CHECK(error.find("unsupported") != std::string::npos);

    // A Back that changes the route cancels work still queued behind it:
    // fill one frame's command budget, then queue Back plus a source add.
    for (int i = 0; i < platform::ShellRuntime::kMaxCommandsPerFrame; ++i)
        REQUIRE(rt.enqueue(ui::RemoteKey::Right));
    REQUIRE(rt.enqueue(ui::RemoteKey::Back));
    const std::uint64_t staleId =
        rt.submit(platform::ShellRuntime::CommandOp::AddSource, ui::RemoteKey::Enter,
                  "http://host/late.mkv", error);
    REQUIRE(staleId != 0);
    rt.step(t0); // the frame budget is spent on the Rights
    rt.step(t0); // Back applies (route generation bumps), the add is cancelled
    CHECK(rt.route() == "shell");
    CHECK(rt.completion(staleId, error, generation) ==
          platform::ShellRuntime::CommandResult::State::Cancelled);
    CHECK(rt.completion(999999, error, generation) ==
          platform::ShellRuntime::CommandResult::State::Expired);

    std::error_code ec;
    fs::remove(mediaPath, ec);
    fs::remove(sourcesPath, ec);
}
