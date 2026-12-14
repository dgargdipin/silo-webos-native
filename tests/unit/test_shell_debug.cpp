#include <doctest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <httplib/httplib.h>
#include <linux/input.h>
#include <nlohmann/json.hpp>

#include "platform/diagnostics.hpp"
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

// Home is the landing route; the managed source list is behind its Sources
// card. Every test that acts on the list walks this exact path.
void openSources(platform::ShellRuntime& rt, ui::FrameTime t0) {
    if (rt.route() == "sources") return;
    REQUIRE(rt.enqueue(ui::RemoteKey::Up));
    rt.step(t0); // rail card -> action cards
    REQUIRE(rt.enqueue(ui::RemoteKey::Right));
    rt.step(t0); // Add -> Sources
    REQUIRE(rt.enqueue(ui::RemoteKey::Enter));
    rt.step(t0);
    REQUIRE(rt.route() == "sources");
}

} // namespace

TEST_CASE("m3 debug publishes a complete sources tree, the home route") {
    const ui::FrameTime t0{};
    platform::ShellRuntime rt(t0); // no durable path: the list is session-only
    debugapi::Server srv;
    srv.publishState(rt.snapshot(0, 0));
    REQUIRE(srv.start(testConfig()));
    httplib::Client cli("127.0.0.1", srv.port());
    cli.set_default_headers({{"Authorization", "Bearer t"}});

    auto res = cli.Get("/state");
    REQUIRE(res);
    json j = json::parse(res->body);
    // Home is the landing route: whichever screen is active describes itself.
    CHECK(j["route"] == "home");
    CHECK(j["focusedElement"] == "home-add");
    CHECK(j["rails"].empty()); // no library and no saved source: no rails
    {
        const json& els = j["elements"];
        REQUIRE(!els.empty());
        CHECK(els[0]["id"] == "home-root");
        CHECK(els[0]["parentId"].is_null());
        CHECK(byId(els, "home-hero-title")["parentId"] == "home-hero");
        CHECK(byId(els, "home-add")["type"] == "button");
        CHECK(byId(els, "home-sources")["type"] == "button");
        CHECK(byId(els, "home-hero-subtitle")["text"] ==
              "No titles yet. Add a source to get started.");
    }
    // The managed list is one route away, and the gate describes that too.
    REQUIRE(rt.enqueue(ui::RemoteKey::Right));
    rt.step(t0);
    REQUIRE(rt.enqueue(ui::RemoteKey::Enter));
    rt.step(t0);
    srv.publishState(rt.snapshot(0, 0));
    res = cli.Get("/state");
    REQUIRE(res);
    j = json::parse(res->body);
    CHECK(j["route"] == "sources"); // the M2 shell is not a route
    CHECK(j["focusedElement"] == "source-add");
    CHECK(j["rails"].empty()); // rails belong to Home, not to the list
    // Preorder with reconstructible parent references.
    const json els = j["elements"];
    REQUIRE(!els.empty());
    CHECK(els[0]["id"] == "sources-root");
    CHECK(els[0]["parentId"].is_null());
    CHECK(els[0]["rect"] == json{{"x", 0}, {"y", 0}, {"w", 1920}, {"h", 1080}});
    CHECK(byId(els, "sources-title")["parentId"] == "sources-root");
    CHECK(byId(els, "sources-list")["parentId"] == "sources-root");
    CHECK(byId(els, "source-add")["parentId"] == "sources-list");
    CHECK(byId(els, "sources-empty")["parentId"] == "sources-list");
    CHECK(byId(els, "sources-status")["parentId"] == "sources-root");
    CHECK(byId(els, "source-add")["type"] == "button");
    CHECK(byId(els, "sources-title")["type"] == "label");
    CHECK(byId(els, "source-add")["rect"]["x"] == 88);
    CHECK(byId(els, "source-add")["rect"]["y"] == 160);
    CHECK(byId(els, "source-add")["rect"]["w"] == 1744);
    CHECK(byId(els, "source-add")["rect"]["h"] == 72);
    CHECK(byId(els, "source-add")["visible"] == true);

    // Idle player snapshot: zero counters, null path/track selections.
    CHECK(j["player"]["subtitleInventory"].empty());
    CHECK(j["player"]["servedPath"].is_null());
    CHECK(j["player"]["cueCounts"] == json{{"packets", 0}, {"decoded", 0}, {"bitmapBuffered", 0}});
    CHECK(j["player"]["cue"]["visible"] == false);
    CHECK(j["player"]["trackStates"]["audioStreamIndex"].is_null());
    CHECK(j["player"]["trackStates"]["subtitleStreamIndex"].is_null());

    // Typed playback-loop additions: an unknown fact is null, never a zero.
    CHECK_FALSE(j["resume"]["identityKnown"]);
    CHECK(j["resume"]["offeredPositionNs"].is_null());
    CHECK(j["resume"]["decision"].is_null());
    CHECK_FALSE(j["resume"]["watched"]);
    CHECK(j["ui"]["chapter"].is_null());
    CHECK_FALSE(j["ui"]["hud"]["visible"]);
    // No text engine on the headless runtime: the baked font is the fallback,
    // and the reason is published instead of silently substituted.
    CHECK(j["font"]["backend"] == "bitmap");
    REQUIRE_FALSE(j["font"]["fallbackReason"].is_null());
    CHECK(j["font"]["fallbackReason"] == "no text engine");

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

TEST_CASE("m3 debug keys share the physical handler") {
    const ui::FrameTime t0{};
    platform::ShellRuntime rt(t0);
    REQUIRE(rt.addSource("http://host/a.mkv").outcome == platform::SourceOutcome::SessionOnly);
    REQUIRE(rt.addSource("http://host/b.mkv").outcome == platform::SourceOutcome::SessionOnly);
    openSources(rt, t0);
    debugapi::Server srv;
    srv.publishState(rt.snapshot(0, 0));
    srv.setKeySubmitHandler([&rt](ui::RemoteKey k) {
        debugapi::Server::CommandAck ack;
        ack.id = rt.submit(platform::ShellRuntime::CommandOp::Key, k, {}, ack.error);
        ack.accepted = ack.id != 0;
        return ack;
    });
    REQUIRE(srv.start(testConfig()));
    httplib::Client cli("127.0.0.1", srv.port());
    cli.set_default_headers({{"Authorization", "Bearer t"}});

    auto res = cli.Post("/input", R"({"key":"up"})", "application/json");
    REQUIRE(res);
    CHECK(res->status == 200);
    const json admitted = json::parse(res->body);
    CHECK(admitted.value("queued", false));
    CHECK(admitted.value("id", 0) != 0); // pollable, not an execution claim
    CHECK(admitted.value("key", "") == "up");
    CHECK_FALSE(admitted.contains("ok"));
    CHECK(rt.focusedId() == "source-1"); // queued, not yet stepped
    rt.step(t0);
    CHECK(rt.focusedId() == "source-0");
    res = cli.Post("/input", R"({"key":"enter"})", "application/json");
    REQUIRE(res);
    rt.step(t0);
    // The list row the viewer moved to is the one that opens.
    const auto opened = rt.takePendingOpen();
    REQUIRE(opened.has_value());
    CHECK(opened->uri == "http://host/a.mkv");

    // Physical path: evdev codes -> same semantic keys -> same screen result.
    platform::ShellRuntime rt2(t0);
    rt2.addSource("http://host/a.mkv");
    rt2.addSource("http://host/b.mkv");
    openSources(rt2, t0);
    platform::RemoteInput physical;
    auto up = physical.onKey(KEY_UP, true, t0);
    REQUIRE(up.has_value());
    CHECK(rt2.enqueue(*up));
    rt2.step(t0);
    CHECK(rt2.focusedId() == "source-0");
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

TEST_CASE("m3 debug input is bounded") {
    const ui::FrameTime t0{};
    platform::ShellRuntime rt(t0);
    REQUIRE(rt.addSource("http://host/a.mkv").outcome == platform::SourceOutcome::SessionOnly);
    REQUIRE(rt.addSource("http://host/b.mkv").outcome == platform::SourceOutcome::SessionOnly);
    openSources(rt, t0);
    debugapi::Server srv;
    srv.publishState(rt.snapshot(0, 0));
    srv.setKeySubmitHandler([&rt](ui::RemoteKey k) {
        debugapi::Server::CommandAck ack;
        ack.id = rt.submit(platform::ShellRuntime::CommandOp::Key, k, {}, ack.error);
        ack.accepted = ack.id != 0;
        return ack;
    });
    REQUIRE(srv.start(testConfig()));
    httplib::Client cli("127.0.0.1", srv.port());
    cli.set_default_headers({{"Authorization", "Bearer t"}});

    for (std::size_t i = 0; i < platform::ShellRuntime::kMaxQueued; ++i)
        REQUIRE(rt.enqueue(ui::RemoteKey::Down));
    auto res = cli.Post("/input", R"({"key":"down"})", "application/json");
    REQUIRE(res);
    CHECK(res->status == 503); // full queue is surfaced, not dropped silently
    // Drains in bounded per-frame batches (kMaxCommandsPerFrame each).
    for (int i = 0; i < 8; ++i) rt.step(t0);
    res = cli.Post("/input", R"({"key":"enter"})", "application/json");
    REQUIRE(res);
    CHECK(res->status == 200);
    // FIFO: 64 downs then enter; focus clamps at the last row, which opens.
    for (int i = 0; i < 8; ++i) rt.step(t0);
    const auto opened = rt.takePendingOpen();
    REQUIRE(opened.has_value());
    CHECK(opened->uri == "http://host/b.mkv");
    srv.stop();
}

TEST_CASE("m3 home is the landing route and the source list is one Back away") {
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
    CHECK(rt.route() == "home");
    CHECK(rt.focusedId() == "home-ra-0"); // newest saved source first
    CHECK(ui::findElement(rt.root(), "home-hero-title") != nullptr);
    {
        const auto st = rt.snapshot(0, 0);
        CHECK(st.route == "home");
        CHECK(st.focusedElement == "home-ra-0");
        CHECK(st.rails == std::vector<std::string>{"home-ra-rail"});
    }
    // The list is managed behind the Sources card; Back returns to the rail
    // that opened it, with the card still focused.
    REQUIRE(rt.enqueue(ui::RemoteKey::Up));
    rt.step(t0);
    REQUIRE(rt.enqueue(ui::RemoteKey::Right));
    rt.step(t0);
    REQUIRE(rt.enqueue(ui::RemoteKey::Enter));
    rt.step(t0);
    REQUIRE(rt.route() == "sources");
    CHECK(rt.focusedId() == "source-0");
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
    CHECK(rt.route() == "home");
    CHECK(rt.focusedId() == "home-sources"); // where the viewer left it
    CHECK(ui::findElement(rt.root(), "home-hero-title") != nullptr);

    // Empty home: the honest empty state and the add entry, nothing invented.
    const fs::path emptyPath = fs::temp_directory_path() / "silo-route-empty.json";
    std::ofstream(emptyPath) << "{\"version\":1,\"sources\":[],\"selected\":-1}";
    platform::ShellRuntime emptyRt(t0, emptyPath.string());
    CHECK(emptyRt.route() == "home");
    CHECK(emptyRt.focusedId() == ui::HomeScreen::kAddCardId);
    CHECK(emptyRt.snapshot(0, 0).rails.empty());
    CHECK(ui::findElement(emptyRt.root(), "home-hero-subtitle")->text.find("Add a source") !=
          std::string::npos);
    REQUIRE(emptyRt.enqueue(ui::RemoteKey::Enter));
    emptyRt.step(t0);
    CHECK(emptyRt.route() == "add-source"); // the add entry is reachable from Home
    REQUIRE(emptyRt.enqueue(ui::RemoteKey::Back));
    emptyRt.step(t0);
    CHECK(emptyRt.route() == "home");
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
        CHECK(rt.route() == "home");
        CHECK(rt.focusedId() == ui::HomeScreen::kAddCardId); // no sources yet
        CHECK(rt.addSource(mediaPath.string()).outcome == platform::SourceOutcome::Applied);
        // Home's Recently Added rail follows the committed model.
        CHECK_FALSE(rt.snapshot(0, 0).rails.empty());
        // Refused mutations are classified, never silently ignored.
        CHECK(rt.addSource(mediaPath.string()).outcome == platform::SourceOutcome::Rejected);
        CHECK(rt.addSource("smb://nas/x.mkv").outcome == platform::SourceOutcome::Rejected);
        CHECK(rt.addSource("http://host/b.mkv").outcome == platform::SourceOutcome::Applied);
        CHECK(rt.removeSource("http://host/b.mkv").outcome == platform::SourceOutcome::Applied);
        CHECK(rt.removeSource("http://host/b.mkv").outcome == platform::SourceOutcome::Rejected);
        openSources(rt, t0);
        CHECK(rt.focusedId() == "source-0");
    }
    // Survives a restart: the JSON file holds the remaining source.
    platform::ShellRuntime reloaded(t0, sourcesPath.string());
    CHECK(reloaded.route() == "home");
    openSources(reloaded, t0);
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
    // Home has no rail yet: the landing screen says the library is empty.
    CHECK(rt.snapshot(0, 0).rails.empty());
    rt.step(t0);
    CHECK(rt.snapshot(0, 0).rails == std::vector<std::string>{"home-ra-rail"});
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

    // A source mutation is not a route key: an add admitted behind Back still
    // runs on the frame it was admitted for, and Back on the landing route
    // invents no screen.
    const std::uint64_t lateId =
        rt.submit(platform::ShellRuntime::CommandOp::AddSource, ui::RemoteKey::Enter,
                  "http://host/late.mkv", error);
    REQUIRE(lateId != 0);
    REQUIRE(rt.enqueue(ui::RemoteKey::Back));
    rt.step(t0);
    CHECK(rt.route() == "home");
    CHECK(rt.completion(lateId, error, generation) ==
          platform::ShellRuntime::CommandResult::State::Applied);
    CHECK(rt.completion(999999, error, generation) ==
          platform::ShellRuntime::CommandResult::State::Expired);

    std::error_code ec;
    fs::remove(mediaPath, ec);
    fs::remove(sourcesPath, ec);
}

TEST_CASE("m3 admitted command is pending until the frame thread applies it") {
    namespace fs = std::filesystem;
    const fs::path sourcesPath = fs::temp_directory_path() / "silo-pending-sources.json";
    {
        std::error_code ec;
        fs::remove(sourcesPath, ec);
    }
    const ui::FrameTime t0{};
    platform::ShellRuntime rt(t0, sourcesPath.string());
    std::string error;
    std::uint64_t generation = 0;
    const std::uint64_t id = rt.submit(platform::ShellRuntime::CommandOp::AddSource,
                                       ui::RemoteKey::Enter, "http://host/pending.mkv", error);
    REQUIRE(id != 0);
    CHECK(rt.completion(id, error, generation) ==
          platform::ShellRuntime::CommandResult::State::Pending);
    CHECK(error.empty()); // pending is not a failure claim
    rt.step(t0);
    CHECK(rt.completion(id, error, generation) ==
          platform::ShellRuntime::CommandResult::State::Applied);
    std::error_code ec;
    fs::remove(sourcesPath, ec);
}

TEST_CASE("m3 back is admitted above a saturated queue without rewriting admitted work") {
    namespace fs = std::filesystem;
    const fs::path sourcesPath = fs::temp_directory_path() / "silo-saturated-sources.json";
    std::ofstream(sourcesPath) << "{\"version\":1,\"sources\":[{\"uri\":\"http://host/one.mkv\"}]}";
    const ui::FrameTime t0{};
    platform::ShellRuntime rt(t0, sourcesPath.string());
    openSources(rt, t0);

    std::string error;
    std::uint64_t generation = 0;
    std::vector<std::uint64_t> downIds;
    for (std::size_t i = 0; i + 1 < platform::ShellRuntime::kMaxQueued; ++i) {
        const std::uint64_t id =
            rt.submit(platform::ShellRuntime::CommandOp::Key, ui::RemoteKey::Down, {}, error);
        REQUIRE(id != 0);
        downIds.push_back(id);
    }
    // The last ordinary slot holds the only command that opens a source.
    const std::uint64_t openId = rt.submit(platform::ShellRuntime::CommandOp::Key,
                                           ui::RemoteKey::Enter, {}, error);
    REQUIRE(openId != 0);
    CHECK(rt.submit(platform::ShellRuntime::CommandOp::Key, ui::RemoteKey::Enter, {}, error) == 0);
    CHECK(error.find("full") != std::string::npos); // full queue is surfaced, not dropped
    // Back still fits, and its reserved slot does not free ordinary room.
    CHECK(rt.enqueue(ui::RemoteKey::Back));
    CHECK_FALSE(rt.enqueue(ui::RemoteKey::Right));
    for (std::uint64_t id : downIds)
        CHECK(rt.completion(id, error, generation) ==
              platform::ShellRuntime::CommandResult::State::Pending);

    // The open command is applied as itself: the route is unchanged until the
    // Back admitted behind it runs, and the open request is observable.
    bool sawOpen = false;
    for (int frame = 0; frame < 16 &&
                        rt.completion(openId, error, generation) ==
                            platform::ShellRuntime::CommandResult::State::Pending;
         ++frame) {
        rt.step(t0);
        if (rt.takePendingOpen().has_value()) sawOpen = true;
    }
    CHECK(sawOpen);
    CHECK(rt.completion(openId, error, generation) ==
          platform::ShellRuntime::CommandResult::State::Applied);
    CHECK(rt.route() == "sources");
    for (std::uint64_t id : downIds)
        CHECK(rt.completion(id, error, generation) ==
              platform::ShellRuntime::CommandResult::State::Applied);
    rt.step(t0); // the reserved Back applies last, in admission order
    CHECK(rt.route() == "home"); // Back returns to the landing route
    CHECK_FALSE(rt.takePendingOpen().has_value());
    std::error_code ec;
    fs::remove(sourcesPath, ec);
}

TEST_CASE("m3 route change cancels commands admitted before it") {
    namespace fs = std::filesystem;
    const fs::path sourcesPath = fs::temp_directory_path() / "silo-cancel-sources.json";
    std::ofstream(sourcesPath) << "{\"version\":1,\"sources\":[{\"uri\":\"http://host/one.mkv\"}]}";
    const ui::FrameTime t0{};
    platform::ShellRuntime rt(t0, sourcesPath.string());

    std::string error;
    std::uint64_t generation = 0;
    // Up reaches the add row, Enter opens the add screen: that route change is
    // the boundary a command admitted for the list must not cross.
    const std::uint64_t upId = rt.submit(platform::ShellRuntime::CommandOp::Key,
                                         ui::RemoteKey::Up, {}, error);
    REQUIRE(upId != 0);
    const std::uint64_t openId = rt.submit(platform::ShellRuntime::CommandOp::Key,
                                           ui::RemoteKey::Enter, {}, error);
    REQUIRE(openId != 0);
    const std::uint64_t staleId =
        rt.submit(platform::ShellRuntime::CommandOp::AddSource, ui::RemoteKey::Enter,
                  "http://host/late.mkv", error);
    REQUIRE(staleId != 0);
    std::uint64_t admittedGeneration = 0;
    CHECK(rt.completion(staleId, error, admittedGeneration) ==
          platform::ShellRuntime::CommandResult::State::Pending);
    rt.step(t0);
    CHECK(rt.route() == "add-source");
    CHECK(rt.completion(upId, error, generation) ==
          platform::ShellRuntime::CommandResult::State::Applied);
    CHECK(rt.completion(openId, error, generation) ==
          platform::ShellRuntime::CommandResult::State::Applied);
    CHECK(rt.completion(staleId, error, generation) ==
          platform::ShellRuntime::CommandResult::State::Cancelled);
    CHECK(error == "route changed");
    CHECK(generation != admittedGeneration); // the new route generation is published
    media::SourcesModel stored;
    REQUIRE(stored.load(sourcesPath.string(), error));
    CHECK(stored.sources().size() == 1); // the cancelled add wrote nothing
    std::error_code ec;
    fs::remove(sourcesPath, ec);
}

TEST_CASE("m3 unknown command ids expire instead of reporting pending") {
    const ui::FrameTime t0{};
    platform::ShellRuntime rt(t0);
    std::string error;
    std::uint64_t generation = 0;
    CHECK(rt.completion(0, error, generation) ==
          platform::ShellRuntime::CommandResult::State::Expired);
    CHECK_FALSE(error.empty());
    CHECK(rt.completion(999999, error, generation) ==
          platform::ShellRuntime::CommandResult::State::Expired);
    const std::uint64_t id =
        rt.submit(platform::ShellRuntime::CommandOp::Key, ui::RemoteKey::Enter, {}, error);
    REQUIRE(id != 0);
    rt.step(t0);
    CHECK(rt.completion(id, error, generation) ==
          platform::ShellRuntime::CommandResult::State::Applied);
    CHECK(rt.completion(id + 1, error, generation) ==
          platform::ShellRuntime::CommandResult::State::Expired);
}

TEST_CASE("m3 concurrent admission while stepping keeps FIFO and loses nothing") {
    namespace fs = std::filesystem;
    const ui::FrameTime t0{};
    constexpr int kPerThread = 4;
    constexpr int kThreads = 2;
    for (int round = 0; round < 8; ++round) {
        const fs::path sourcesPath = fs::temp_directory_path() /
                                     ("silo-concurrent-sources-" + std::to_string(round) + ".json");
        {
            std::error_code ec;
            fs::remove(sourcesPath, ec);
        }
        platform::ShellRuntime rt(t0, sourcesPath.string());
        std::vector<std::uint64_t> ids[kThreads];
        std::atomic<int> ready{0};
        std::atomic<int> done{0};
        std::atomic<bool> go{false};
        auto submitter = [&](int thread) {
            ids[thread].reserve(kPerThread);
            ready.fetch_add(1);
            while (!go.load()) {
            }
            for (int i = 0; i < kPerThread; ++i) {
                std::string error;
                ids[thread].push_back(rt.submit(
                    platform::ShellRuntime::CommandOp::AddSource, ui::RemoteKey::Enter,
                    "http://h" + std::to_string(thread) + "/" + std::to_string(i) + ".mkv", error));
            }
            done.fetch_add(1);
        };
        std::thread a(submitter, 0);
        std::thread b(submitter, 1);
        while (ready.load() < kThreads) {
        }
        go.store(true);
        while (done.load() < kThreads) rt.step(t0); // frame thread races the submitters
        a.join();
        b.join();
        for (int drain = 0; drain < 8; ++drain) rt.step(t0);
        openSources(rt, t0);

        // Application order is the model order, so row order is FIFO evidence.
        std::vector<std::string> rows;
        for (int i = 0; i < kThreads * kPerThread; ++i) {
            const ui::Element* row = ui::findElement(rt.root(), "source-" + std::to_string(i));
            REQUIRE(row != nullptr);
            rows.push_back(row->text);
        }
        CHECK(std::set<std::string>(rows.begin(), rows.end()).size() == kThreads * kPerThread);
        std::string error;
        std::uint64_t generation = 0;
        for (int thread = 0; thread < kThreads; ++thread) {
            REQUIRE(ids[thread].size() == kPerThread);
            int previous = -1;
            for (int i = 0; i < kPerThread; ++i) {
                REQUIRE(ids[thread][i] != 0);
                const std::string uri =
                    "http://h" + std::to_string(thread) + "/" + std::to_string(i) + ".mkv";
                const auto at = std::find(rows.begin(), rows.end(), uri);
                REQUIRE(at != rows.end()); // no admitted command is lost
                const int position = static_cast<int>(at - rows.begin());
                CHECK(position > previous); // per-thread admission order is preserved
                previous = position;
                CHECK(rt.completion(ids[thread][i], error, generation) ==
                      platform::ShellRuntime::CommandResult::State::Applied);
            }
        }
        std::error_code ec;
        fs::remove(sourcesPath, ec);
    }
}

TEST_CASE("m3 back in the same batch cancels an Enter that already opened") {
    namespace fs = std::filesystem;
    const fs::path mediaPath = fs::temp_directory_path() / "silo-enter-back.mkv";
    std::ofstream(mediaPath) << "x";
    const fs::path sourcesPath = fs::temp_directory_path() / "silo-enter-back.json";
    {
        media::SourcesModel model;
        std::string error;
        REQUIRE(model.add(mediaPath.string(), error));
        REQUIRE(model.save(sourcesPath.string(), error));
    }
    const ui::FrameTime t0{};
    platform::ShellRuntime rt(t0, sourcesPath.string());
    REQUIRE(rt.route() == "home");
    // The rail card opens Detail; the play request is admitted there.
    REQUIRE(rt.enqueue(ui::RemoteKey::Enter));
    rt.step(t0);
    REQUIRE(rt.route() == "detail");
    // Enter then Back before the frame thread applies either of them.
    REQUIRE(rt.enqueue(ui::RemoteKey::Enter));
    REQUIRE(rt.enqueue(ui::RemoteKey::Back));
    for (int i = 0; i < 4; ++i) rt.step(t0);
    CHECK(rt.route() == "home"); // Back leaves Detail for the rail behind it
    CHECK_FALSE(rt.takePendingOpen().has_value()); // nothing to start after Back
    CHECK(rt.snapshot(0, 0).focusedElement == "home-ra-0");
    std::error_code ec;
    fs::remove(mediaPath, ec);
    fs::remove(sourcesPath, ec);
}

TEST_CASE("m3 add source route types a url, persists it and returns to the list") {
    namespace fs = std::filesystem;
    const fs::path sourcesPath = fs::temp_directory_path() / "silo-add-route.json";
    {
        std::error_code ec;
        fs::remove(sourcesPath, ec);
    }
    const ui::FrameTime t0{};
    platform::ShellRuntime rt(t0, sourcesPath.string());
    REQUIRE(rt.focusedId() == ui::HomeScreen::kAddCardId);
    REQUIRE(rt.enqueue(ui::RemoteKey::Enter));
    rt.step(t0);
    // The add route is now the visible screen and owns focus.
    REQUIRE(ui::findElement(rt.root(), "text-entry-value") != nullptr);

    // The grid is painted with at least one reachable character key; typing
    // itself is covered by the add-source and text-entry unit suites.
    CHECK(ui::findElement(rt.root(), "text-entry-key-h") != nullptr);
    CHECK(ui::findElement(rt.root(), "text-entry-key-symbols") != nullptr);
    // Cancelling returns Home (the route that opened it) without adding anything.
    REQUIRE(rt.enqueue(ui::RemoteKey::Back));
    rt.step(t0);
    CHECK(ui::findElement(rt.root(), "text-entry-value") == nullptr);
    CHECK(rt.route() == "home");
    CHECK_FALSE(fs::exists(sourcesPath));
    std::error_code ec;
    fs::remove(sourcesPath, ec);
}

TEST_CASE("m3 a failed source save is rejected and leaves the visible model unchanged") {
    namespace fs = std::filesystem;
    // A store path whose parent directory does not exist: the write cannot land,
    // so the mutation must never be reported applied (Astra P0.7).
    const fs::path sourcesPath =
        fs::temp_directory_path() / "silo-missing-parent" / "sources.json";
    std::error_code ec;
    fs::remove_all(sourcesPath.parent_path(), ec);
    const ui::FrameTime t0{};
    platform::ShellRuntime rt(t0, sourcesPath.string());
    openSources(rt, t0);
    REQUIRE(rt.route() == "sources");
    REQUIRE(ui::findElement(rt.root(), "sources-empty") != nullptr);

    const platform::SourceResult direct = rt.addSource("http://host/x.mkv");
    CHECK(direct.outcome == platform::SourceOutcome::Rejected);
    CHECK_FALSE(direct.reason.empty());
    CHECK(ui::findElement(rt.root(), "source-0") == nullptr); // model unchanged
    CHECK(ui::findElement(rt.root(), "sources-empty") != nullptr);

    std::string error;
    std::uint64_t generation = 0;
    bool durable = true;
    const std::uint64_t id = rt.submit(platform::ShellRuntime::CommandOp::AddSource,
                                       ui::RemoteKey::Enter, "http://host/y.mkv", error);
    REQUIRE(id != 0);
    rt.step(t0);
    CHECK(rt.completion(id, error, generation, &durable) ==
          platform::ShellRuntime::CommandResult::State::Rejected);
    CHECK_FALSE(error.empty());
    CHECK(ui::findElement(rt.root(), "source-0") == nullptr);
    CHECK(ui::findElement(rt.root(), "sources-status")->text == error); // named on screen
    CHECK_FALSE(fs::exists(sourcesPath));
}

TEST_CASE("m3 a runtime with no durable path reports source mutations session-only") {
    const ui::FrameTime t0{};
    platform::ShellRuntime rt(t0); // no verified state directory
    CHECK(rt.route() == "home"); // the browser is the landing route, session-only

    const platform::SourceResult added = rt.addSource("http://host/session.mkv");
    CHECK(added.outcome == platform::SourceOutcome::SessionOnly);
    CHECK(added.reason == "session only: no durable state directory");
    CHECK(rt.sourceStatus() == "Added for this session only (no durable state directory)");

    // The command completion says applied in memory, explicitly not durable.
    std::string error;
    std::uint64_t generation = 0;
    bool durable = true;
    const std::uint64_t id = rt.submit(platform::ShellRuntime::CommandOp::AddSource,
                                       ui::RemoteKey::Enter, "http://host/two.mkv", error);
    REQUIRE(id != 0);
    rt.step(t0);
    CHECK(rt.completion(id, error, generation, &durable) ==
          platform::ShellRuntime::CommandResult::State::Applied);
    CHECK_FALSE(durable);
    CHECK(error == "session only: no durable state directory");

    const platform::SourceResult removed = rt.removeSource("http://host/two.mkv");
    CHECK(removed.outcome == platform::SourceOutcome::SessionOnly);
    CHECK(rt.sourceStatus() == "Removed for this session only (no durable state directory)");
}

TEST_CASE("m3 opening and closing the add-source screen bumps the route generation") {
    namespace fs = std::filesystem;
    const fs::path sourcesPath = fs::temp_directory_path() / "silo-route-generation.json";
    std::ofstream(sourcesPath) << "{\"version\":1,\"sources\":[{\"uri\":\"http://host/one.mkv\"}]}";
    const ui::FrameTime t0{};
    platform::ShellRuntime rt(t0, sourcesPath.string());
    openSources(rt, t0);
    std::string error;
    // An unknown id publishes the current generation without claiming progress.
    auto generation = [&rt, &error] {
        std::uint64_t value = 0;
        CHECK(rt.completion(0, error, value) ==
              platform::ShellRuntime::CommandResult::State::Expired);
        return value;
    };
    const std::uint64_t onSources = generation();

    // Up from the only row reaches the add row; Enter opens the add route.
    REQUIRE(rt.enqueue(ui::RemoteKey::Up));
    rt.step(t0);
    REQUIRE(rt.focusedId() == ui::SourcesScreen::kAddRowId);
    REQUIRE(rt.enqueue(ui::RemoteKey::Enter));
    rt.step(t0);
    CHECK(rt.route() == "add-source"); // the route identifier follows the screen
    CHECK(rt.snapshot(0, 0).route == "add-source");
    const std::uint64_t onAddScreen = generation();
    CHECK(onAddScreen > onSources);

    // Closing the add screen returns to the list with another generation.
    REQUIRE(rt.enqueue(ui::RemoteKey::Back));
    rt.step(t0);
    CHECK(rt.route() == "sources");
    CHECK(generation() > onAddScreen);
    std::error_code ec;
    fs::remove(sourcesPath, ec);
}

TEST_CASE("m3 a command queued for the source list never acts on the add screen") {
    namespace fs = std::filesystem;
    const fs::path sourcesPath = fs::temp_directory_path() / "silo-stale-route.json";
    std::ofstream(sourcesPath) << "{\"version\":1,\"sources\":[{\"uri\":\"http://host/one.mkv\"}]}";
    const ui::FrameTime t0{};
    platform::ShellRuntime rt(t0, sourcesPath.string());
    openSources(rt, t0);
    // Fill one frame's budget on the list, then queue the activation that opens
    // the add screen, then a key that was meant for the list.
    for (int i = 0; i < platform::ShellRuntime::kMaxCommandsPerFrame; ++i)
        REQUIRE(rt.enqueue(ui::RemoteKey::Up));
    REQUIRE(rt.enqueue(ui::RemoteKey::Enter));
    std::string error;
    const std::uint64_t stale =
        rt.submit(platform::ShellRuntime::CommandOp::Key, ui::RemoteKey::Down, {}, error);
    REQUIRE(stale != 0);
    rt.step(t0); // the frame budget is spent on the Ups
    rt.step(t0); // Enter opens the add screen and bumps the generation
    CHECK(rt.route() == "add-source");
    std::uint64_t generation = 0;
    CHECK(rt.completion(stale, error, generation) ==
          platform::ShellRuntime::CommandResult::State::Cancelled);
    CHECK(error == "route changed");
    std::error_code ec;
    fs::remove(sourcesPath, ec);
}

TEST_CASE("m3 an unavailable source is retried from the remote until it appears") {
    namespace fs = std::filesystem;
    const fs::path mediaPath = fs::temp_directory_path() / "silo-retry-media.mkv";
    {
        std::error_code ec;
        fs::remove(mediaPath, ec);
    }
    const fs::path sourcesPath = fs::temp_directory_path() / "silo-retry-sources.json";
    std::ofstream(sourcesPath) << "{\"version\":1,\"sources\":[{\"uri\":\"" + mediaPath.string() +
                                      "\"},{\"uri\":\"http://host/two.mkv\"}],\"selected\":0}";
    const ui::FrameTime t0{};
    platform::ShellRuntime rt(t0, sourcesPath.string());
    openSources(rt, t0);
    REQUIRE(rt.route() == "sources");
    REQUIRE(rt.focusedId() == "source-0"); // unavailable, still focusable
    REQUIRE_FALSE(rt.snapshot(0, 0).elements.empty());

    // Enter opens the recovery actions instead of opening the media.
    REQUIRE(rt.enqueue(ui::RemoteKey::Enter));
    rt.step(t0);
    CHECK(rt.focusedId() == ui::SourcesScreen::kRetryId);
    CHECK_FALSE(rt.takePendingOpen().has_value());

    // Retry while the file is missing: still unavailable, and it says so.
    REQUIRE(rt.enqueue(ui::RemoteKey::Enter));
    rt.step(t0);
    CHECK(rt.focusedId() == ui::SourcesScreen::kRetryId);
    CHECK(rt.sourceStatus().find("Still unavailable") != std::string::npos);

    // The file appears; Retry now recovers the row and closes the actions.
    std::ofstream(mediaPath) << "x";
    REQUIRE(rt.enqueue(ui::RemoteKey::Enter));
    rt.step(t0);
    CHECK(rt.focusedId() == "source-0");
    CHECK(rt.sourceStatus().empty());
    REQUIRE(rt.enqueue(ui::RemoteKey::Enter));
    rt.step(t0);
    const auto open = rt.takePendingOpen();
    REQUIRE(open.has_value());
    CHECK(open->uri == mediaPath.string());
    std::error_code ec;
    fs::remove(mediaPath, ec);
    fs::remove(sourcesPath, ec);
}

TEST_CASE("m3 an unavailable source is removed from the remote, durably") {
    namespace fs = std::filesystem;
    const fs::path sourcesPath = fs::temp_directory_path() / "silo-remove-recovery.json";
    std::ofstream(sourcesPath) <<
        "{\"version\":1,\"sources\":[{\"uri\":\"/nonexistent/silo-gone.mkv\"},"
        "{\"uri\":\"http://host/two.mkv\"}],\"selected\":0}";
    const ui::FrameTime t0{};
    platform::ShellRuntime rt(t0, sourcesPath.string());
    openSources(rt, t0);
    REQUIRE(rt.focusedId() == "source-0");
    REQUIRE_FALSE(rt.snapshot(0, 0).elements.empty());

    REQUIRE(rt.enqueue(ui::RemoteKey::Enter)); // recovery actions
    rt.step(t0);
    REQUIRE(rt.focusedId() == ui::SourcesScreen::kRetryId);
    REQUIRE(rt.enqueue(ui::RemoteKey::Down)); // Remove
    rt.step(t0);
    REQUIRE(rt.focusedId() == ui::SourcesScreen::kRemoveId);
    std::string error;
    const std::uint64_t removeId =
        rt.submit(platform::ShellRuntime::CommandOp::Key, ui::RemoteKey::Enter, {}, error);
    REQUIRE(removeId != 0);
    rt.step(t0);
    std::uint64_t generation = 0;
    bool durable = false;
    CHECK(rt.completion(removeId, error, generation, &durable) ==
          platform::ShellRuntime::CommandResult::State::Applied);
    CHECK(durable);
    CHECK(rt.focusedId() == "source-0"); // the remaining row took its place
    CHECK(ui::findElement(rt.root(), "source-1") == nullptr);

    // The removal is durable, not just visible.
    media::SourcesModel reloaded;
    REQUIRE(reloaded.load(sourcesPath.string(), error));
    REQUIRE(reloaded.sources().size() == 1);
    CHECK(reloaded.sources()[0].uri == "http://host/two.mkv");
    std::error_code ec;
    fs::remove(sourcesPath, ec);
}

TEST_CASE("m3 adding a source focuses the new row so one Enter opens it") {
    namespace fs = std::filesystem;
    const fs::path sourcesPath = fs::temp_directory_path() / "silo-add-focus.json";
    fs::remove(sourcesPath);
    const ui::FrameTime t0{};
    platform::ShellRuntime rt(t0, sourcesPath.string());
    // Empty Home: the add entry is what it lands on.
    CHECK(rt.route() == "home");
    CHECK(rt.focusedId() == ui::HomeScreen::kAddCardId);
    const platform::SourceResult added = rt.addSource("http://host/one.mkv");
    CHECK(added.outcome != platform::SourceOutcome::Rejected);
    // The list focuses the row that was just added, so one Enter after opening
    // the list opens it (this is what the device batch presses).
    openSources(rt, t0);
    CHECK(rt.focusedId() == "source-0");
    REQUIRE(rt.enqueue(ui::RemoteKey::Enter));
    rt.step(t0);
    const auto open = rt.takePendingOpen();
    REQUIRE(open.has_value());
    CHECK(open->uri == "http://host/one.mkv");
    std::error_code ec;
    fs::remove(sourcesPath, ec);
}

namespace {

// The reporter publishes asynchronously; a test asserts on a settled recorder.
// Flushing first makes the cursor a real boundary: everything before it is
// already published, so a later read cannot be crowded out by an older backlog.
std::uint64_t recorderLatestSeq() {
    platform::recorder().flush();
    std::uint64_t oldest = 0, latest = 0;
    platform::recorder().eventsRange(&oldest, &latest);
    return latest;
}

std::vector<platform::EventRecord> recorderEventsSince(std::uint64_t seq) {
    platform::recorder().flush();
    std::vector<platform::EventRecord> events(platform::Recorder::kEventCapacity);
    const std::size_t count =
        platform::recorder().eventsSince(seq, events.data(), events.size());
    events.resize(count);
    return events;
}

const platform::EventRecord* findEvent(const std::vector<platform::EventRecord>& events,
                                      platform::EventCode code) {
    for (const platform::EventRecord& event : events)
        if (event.code == static_cast<std::uint16_t>(code)) return &event;
    return nullptr;
}

} // namespace

TEST_CASE("m4 diagnostics is served behind the debug token with the state body") {
    const ui::FrameTime t0{};
    platform::ShellRuntime rt(t0, "", /*enableSources=*/true);
    debugapi::Server srv;
    srv.publishState(rt.snapshot(0, 0));
    REQUIRE(srv.start(testConfig()));

    // The existing token gate covers the new endpoints.
    httplib::Client anon("127.0.0.1", srv.port());
    auto res = anon.Get("/diagnostics");
    REQUIRE(res);
    CHECK(res->status == 401);
    res = anon.Get("/events");
    REQUIRE(res);
    CHECK(res->status == 401);

    httplib::Client cli("127.0.0.1", srv.port());
    cli.set_default_headers({{"Authorization", "Bearer t"}});
    platform::recorder().flush();
    res = cli.Get("/diagnostics");
    REQUIRE(res);
    REQUIRE(res->status == 200);
    const json body = json::parse(res->body);
    CHECK(body["schemaVersion"] == 1);
    CHECK(body["bootId"].is_string());
    CHECK(body["bootId"].get<std::string>().size() == 16);
    CHECK(body["build"]["version"].is_string());
    CHECK(body["build"]["commit"].is_string());
    CHECK(body["build"]["dirty"].is_boolean());
    CHECK(body["build"]["mode"] == "production");
    CHECK(body["build"]["features"].is_array());
    // Coverage is described, not assumed: a young process cannot answer 60 s.
    CHECK(body["capture"]["requestedSeconds"] == 60);
    CHECK(body["capture"]["throughSeq"].is_number_unsigned());
    CHECK(body["capture"]["frameHeartbeatAgeMs"].is_number_unsigned());
    CHECK(body["capture"]["lastFramePhase"].is_string());
    CHECK(body["capture"]["complete"].is_boolean());
    CHECK(body["capture"]["monoNs"].is_string()); // nanoseconds are decimal strings
    // The /state body rides along, unchanged.
    CHECK(body["state"]["route"] == "home");
    CHECK(body["events"].is_array());
    REQUIRE(!body["events"].empty());
    CHECK(body["samples"].is_array());
    CHECK(body["recorder"]["capacity"] == 4096);
    CHECK(body["recorder"]["criticalCapacity"] == 128);
    CHECK(body["recorder"]["producerDrops"].is_number_unsigned());
    CHECK(body["recorder"]["lockFree64"].is_boolean());
    CHECK(body["recorder"]["detailLevel"] == "info");
    CHECK(body["clockAnchors"].is_array());
    REQUIRE(!body["clockAnchors"].empty());
    CHECK(body["critical"].is_array());
    CHECK(body["incidents"].is_array());
    // The server's own lifecycle is in the history it serves.
    bool listening = false;
    for (const auto& event : body["events"]) {
        CHECK(event["seq"].is_number_unsigned());
        CHECK(event["monoNs"].is_string());
        CHECK(event["level"].is_string());
        CHECK(event["subsystem"].is_string());
        CHECK(event["code"].is_string());
        CHECK(event["evidence"].is_string());
        CHECK(event["producer"].is_string());
        if (event["code"] == "debugapi.listening") listening = true;
    }
    CHECK(listening);

    res = cli.Get("/state");
    REQUIRE(res);
    CHECK(json::parse(res->body) == body["state"]);
    // A request for a longer history is clamped, never refused.
    res = cli.Get("/diagnostics?seconds=999999");
    REQUIRE(res);
    CHECK(res->status == 200);
    CHECK(json::parse(res->body)["capture"]["requestedSeconds"] == 180);
    res = cli.Get("/diagnostics?seconds=nope");
    REQUIRE(res);
    CHECK(res->status == 400);
}

TEST_CASE("m4 events are polled from an exclusive cursor with explicit gaps") {
    const ui::FrameTime t0{};
    platform::ShellRuntime rt(t0, "", /*enableSources=*/true);
    debugapi::Server srv;
    srv.publishState(rt.snapshot(0, 0));
    REQUIRE(srv.start(testConfig()));
    httplib::Client cli("127.0.0.1", srv.port());
    cli.set_default_headers({{"Authorization", "Bearer t"}});
    const std::string boot = platform::recorder().bootId();

    platform::recorder().flush();
    auto res = cli.Get("/events?limit=2");
    REQUIRE(res);
    REQUIRE(res->status == 200);
    json page = json::parse(res->body);
    REQUIRE(page["events"].is_array());
    REQUIRE(page["events"].size() == 2);
    CHECK(page["bootId"] == boot);
    CHECK(page["schemaVersion"] == 1);
    CHECK(page["gap"].is_null());
    CHECK(page["hasMore"] == true); // the ring has more than two records
    // `nextSince` is the last cursor handed out: polling from it repeats nothing.
    const std::uint64_t nextSince = page["nextSince"].get<std::uint64_t>();
    CHECK(nextSince == page["events"].back()["seq"].get<std::uint64_t>());
    res = cli.Get("/events?since=" + std::to_string(nextSince) + "&limit=5");
    REQUIRE(res);
    REQUIRE(res->status == 200);
    for (const auto& event : json::parse(res->body)["events"])
        CHECK(event["seq"].get<std::uint64_t>() > nextSince);

    // A cursor from another boot is refused, not silently reinterpreted.
    res = cli.Get("/events?bootId=0000000000000000");
    REQUIRE(res);
    CHECK(res->status == 409);
    CHECK(json::parse(res->body)["error"] == "boot_changed");
    CHECK(json::parse(res->body)["bootId"] == boot);

    // Malformed cursors and limits are refused.
    res = cli.Get("/events?since=x");
    REQUIRE(res);
    CHECK(res->status == 400);
    res = cli.Get("/events?limit=-1");
    REQUIRE(res);
    CHECK(res->status == 400);
}

TEST_CASE("m4 the command lifecycle is recorded with queue and apply costs") {
    const ui::FrameTime t0{};
    platform::ShellRuntime rt(t0, "", /*enableSources=*/true);
    debugapi::Server srv;
    srv.publishState(rt.snapshot(0, 0));
    REQUIRE(srv.start(testConfig()));
    httplib::Client cli("127.0.0.1", srv.port());
    cli.set_default_headers({{"Authorization", "Bearer t"}});

    const std::uint64_t mark = recorderLatestSeq();
    std::string error;
    const std::uint64_t id =
        rt.submit(platform::ShellRuntime::CommandOp::Key, ui::RemoteKey::Right, {}, error);
    REQUIRE(id != 0);
    rt.step(t0);

    const auto events = recorderEventsSince(mark);
    const platform::EventRecord* admitted = findEvent(events, platform::EventCode::CommandAdmitted);
    const platform::EventRecord* started =
        findEvent(events, platform::EventCode::CommandApplyStarted);
    const platform::EventRecord* completed =
        findEvent(events, platform::EventCode::CommandCompleted);
    REQUIRE(admitted != nullptr);
    REQUIRE(started != nullptr);
    REQUIRE(completed != nullptr);
    // All three name the command they are about, so the path is one query.
    CHECK(admitted->commandId == id);
    CHECK(started->commandId == id);
    CHECK(completed->commandId == id);
    // Queue delay and apply duration are measured, not inferred.
    CHECK(started->a >= 0);
    CHECK(completed->a == started->a); // the same queue delay, on both records
    CHECK(completed->b >= 0);          // apply duration
    CHECK(completed->level == static_cast<std::uint8_t>(platform::Level::Info));

    // The same lifecycle is visible through the endpoint the owner will use,
    // polled the way a collector polls it: from a cursor, page by page.
    bool sawCompleted = false;
    std::uint64_t cursor = mark;
    for (int page = 0; page < 16 && !sawCompleted; ++page) {
        auto res = cli.Get("/events?since=" + std::to_string(cursor) + "&limit=256");
        REQUIRE(res);
        REQUIRE(res->status == 200);
        const json body = json::parse(res->body);
        for (const auto& event : body["events"]) {
            if (event["code"] != "command.completed") continue;
            sawCompleted = true;
            CHECK(event["commandId"] == id);
            CHECK(event.contains("a")); // queue delay, in microseconds
            CHECK(event.contains("b")); // apply duration, in microseconds
            CHECK(event["routeAfter"] == "home");
        }
        if (!body["hasMore"].get<bool>()) break;
        cursor = body["nextSince"].get<std::uint64_t>();
    }
    CHECK(sawCompleted);
}

TEST_CASE("m4 a signed link never enters the recorder") {
    const ui::FrameTime t0{};
    platform::ShellRuntime rt(t0, "", /*enableSources=*/true);
    debugapi::Server srv;
    srv.publishState(rt.snapshot(0, 0));
    REQUIRE(srv.start(testConfig()));
    httplib::Client cli("127.0.0.1", srv.port());
    cli.set_default_headers({{"Authorization", "Bearer t"}});

    const std::string link = "https://cdn.example.com/film.mkv?token=SECRET&expires=42";
    REQUIRE(rt.addSource(link).outcome == platform::SourceOutcome::SessionOnly);
    openSources(rt, t0);
    const std::uint64_t mark = recorderLatestSeq();
    std::string error;
    const std::uint64_t id =
        rt.submit(platform::ShellRuntime::CommandOp::Key, ui::RemoteKey::Enter, {}, error);
    REQUIRE(id != 0);
    rt.step(t0);
    REQUIRE(rt.takePendingOpen().has_value());

    const auto events = recorderEventsSince(mark);
    const platform::EventRecord* pending = findEvent(events, platform::EventCode::UiOpenPending);
    REQUIRE(pending != nullptr);
    CHECK(pending->commandId == id);
    // The category is recorded; the link is not.
    CHECK(pending->a == static_cast<std::int64_t>(platform::SourceCategory::Http));

    // And nothing anywhere in the served diagnostics contains the credential.
    platform::recorder().flush();
    auto res = cli.Get("/diagnostics");
    REQUIRE(res);
    REQUIRE(res->status == 200);
    CHECK(res->body.find("SECRET") == std::string::npos);
    CHECK(res->body.find("token=") == std::string::npos);
}
