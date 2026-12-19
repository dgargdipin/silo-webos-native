#include <doctest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <httplib/httplib.h>
#include <linux/input.h>
#include <nlohmann/json.hpp>

#include "media/sources_model.hpp"
#include "media/state_worker.hpp"
#include "platform/application.hpp"
#include "platform/diagnostics.hpp"
#include "platform/remote_input.hpp"
#include "platform/shell_runtime.hpp"
#include "ui/version_picker.hpp"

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

// Walk the root top bar to an item from wherever focus is on a root route.
void focusTopBarItem(platform::ShellRuntime& rt, const std::string& id, ui::FrameTime t0) {
    for (int i = 0; i < 8 && rt.focusedId().rfind("topbar-", 0) != 0; ++i) {
        REQUIRE(rt.enqueue(ui::RemoteKey::Up));
        rt.step(t0);
    }
    REQUIRE(rt.focusedId().rfind("topbar-", 0) == 0);
    const std::vector<std::string> order = {"topbar-search", "topbar-home", "topbar-sources",
                                            "topbar-ether"};
    for (int i = 0; i < 8 && rt.focusedId() != id; ++i) {
        int current = 0;
        for (int j = 0; j < (int)order.size(); ++j)
            if (order[j] == rt.focusedId()) current = j;
        int target = 0;
        for (int j = 0; j < (int)order.size(); ++j)
            if (order[j] == id) target = j;
        REQUIRE(rt.enqueue(current < target ? ui::RemoteKey::Right : ui::RemoteKey::Left));
        rt.step(t0);
    }
    REQUIRE(rt.focusedId() == id);
}

// Home is the landing route; the managed source list is the Sources tab in the
// root top bar. Every test that acts on the list walks this exact path, then
// steps Down from the bar into the list content.
void openSources(platform::ShellRuntime& rt, ui::FrameTime t0) {
    if (rt.route() == "sources") {
        if (rt.focusedId().rfind("topbar-", 0) == 0) {
            REQUIRE(rt.enqueue(ui::RemoteKey::Down));
            rt.step(t0);
        }
        return;
    }
    REQUIRE(rt.route() == "home");
    focusTopBarItem(rt, "topbar-sources", t0);
    REQUIRE(rt.enqueue(ui::RemoteKey::Enter));
    rt.step(t0);
    REQUIRE(rt.route() == "sources");
    REQUIRE(rt.enqueue(ui::RemoteKey::Down));
    rt.step(t0);
}

// A verified state directory whose worker owns the source list. The runtime
// admits mutations to it and adopts its committed answer on a later frame,
// exactly like the device: nothing in this test writes the store itself.
class BoundSources {
public:
    explicit BoundSources(const std::string& tag, const std::string& sourcesJson = "") {
        static int counter = 0;
        root_ = std::filesystem::temp_directory_path() /
                ("silo-bound-" + tag + "-" + std::to_string(::getpid()) + "-" +
                 std::to_string(++counter));
        std::error_code ec;
        std::filesystem::remove_all(root_, ec);
        std::filesystem::create_directories(root_, ec);
        state_ = media::resolveStateDirectoryUnderRoot(root_.string());
        if (!sourcesJson.empty())
            std::ofstream((root_ / media::StateWorker::kSourcesFile).string()) << sourcesJson;
        worker_ = std::make_unique<media::StateWorker>(state_);
    }
    ~BoundSources() {
        worker_.reset();
        std::error_code ec;
        std::filesystem::remove_all(root_, ec);
    }
    BoundSources(const BoundSources&) = delete;
    BoundSources& operator=(const BoundSources&) = delete;

    std::string sourcesPath() const {
        return (root_ / media::StateWorker::kSourcesFile).string();
    }
    media::StateWorker& worker() { return *worker_; }
    void bind(platform::ShellRuntime& rt) { rt.setSourceStore(worker_.get()); }
    const std::filesystem::path& root() const { return root_; }

private:
    std::filesystem::path root_;
    media::StateDirectory state_;
    std::unique_ptr<media::StateWorker> worker_;
};

// The store's honest answer for one settled mutation status.
bool isSettled(platform::ShellRuntime::CommandResult::State state) {
    return state != platform::ShellRuntime::CommandResult::State::Pending &&
           state != platform::ShellRuntime::CommandResult::State::Idle;
}

// Admits one source mutation and pumps the frames the store needs to answer.
platform::ShellRuntime::CommandResult::State mutateNow(
    platform::ShellRuntime& rt, platform::ShellRuntime::CommandOp op, const std::string& uri,
    ui::FrameTime now, std::string* reason = nullptr) {
    std::string error;
    const std::uint64_t id = rt.submit(op, ui::RemoteKey::Enter, uri, error);
    if (id == 0) {
        if (reason) *reason = error;
        return platform::ShellRuntime::CommandResult::State::Rejected;
    }
    for (int attempt = 0; attempt < 1000; ++attempt) {
        rt.step(now);
        std::uint64_t generation = 0;
        std::string why;
        const auto state = rt.completion(id, why, generation);
        if (isSettled(state)) {
            if (reason) *reason = why;
            return state;
        }
        std::this_thread::sleep_for(1ms);
    }
    return platform::ShellRuntime::CommandResult::State::Expired;
}

// Presses one key and steps frames until the store's answer settles its
// command: the frame thread only adopts what the worker committed.
platform::ShellRuntime::CommandResult::State pressNow(platform::ShellRuntime& rt,
                                                      ui::RemoteKey key, ui::FrameTime now) {
    std::string error;
    std::uint64_t generation = 0;
    const std::uint64_t id =
        rt.submit(platform::ShellRuntime::CommandOp::Key, key, {}, error);
    if (id == 0) return platform::ShellRuntime::CommandResult::State::Rejected;
    for (int attempt = 0; attempt < 1000; ++attempt) {
        rt.step(now);
        const auto state = rt.completion(id, error, generation);
        if (isSettled(state)) return state;
        std::this_thread::sleep_for(1ms);
    }
    return platform::ShellRuntime::CommandResult::State::Expired;
}

platform::ShellRuntime::CommandResult::State addSourceNow(
    platform::ShellRuntime& rt, const std::string& uri, ui::FrameTime now,
    std::string* reason = nullptr) {
    return mutateNow(rt, platform::ShellRuntime::CommandOp::AddSource, uri, now, reason);
}

platform::ShellRuntime::CommandResult::State removeSourceNow(
    platform::ShellRuntime& rt, const std::string& uri, ui::FrameTime now,
    std::string* reason = nullptr) {
    return mutateNow(rt, platform::ShellRuntime::CommandOp::RemoveSource, uri, now, reason);
}

// Walks focus onto one Home rail card and opens it, then plays it: the same two
// presses a viewer uses, so the test exercises the real routing instead of a
// private hook.
bool openFromHome(platform::ShellRuntime& rt, const std::string& cardId, ui::FrameTime now) {
    if (rt.route() != "home") {
        REQUIRE(pressNow(rt, ui::RemoteKey::Back, now));
        REQUIRE(rt.route() == "home");
    }
    if (rt.focusedId().rfind("topbar-", 0) == 0) pressNow(rt, ui::RemoteKey::Down, now);
    for (int row = 0; row < 8 && rt.focusedId() != cardId; ++row) {
        for (int i = 0; i < 20; ++i) pressNow(rt, ui::RemoteKey::Left, now);
        for (int i = 0; i < 20 && rt.focusedId() != cardId; ++i) {
            pressNow(rt, ui::RemoteKey::Right, now);
            if (rt.focusedId() == cardId) break;
        }
        if (rt.focusedId() == cardId) break;
        const std::string before = rt.focusedId();
        pressNow(rt, ui::RemoteKey::Down, now);
        if (rt.focusedId() == before) break;
    }
    if (rt.focusedId() != cardId) return false;
    if (pressNow(rt, ui::RemoteKey::Enter, now) !=
        platform::ShellRuntime::CommandResult::State::Applied)
        return false;
    return rt.route() == "detail";
}

// A test that injects a store fault always clears it, even on a failed check.
struct StoreFaultGuard {
    explicit StoreFaultGuard(media::WriteFault fault, int delayMs = 0) {
        media::setWriteFault(fault, delayMs);
    }
    ~StoreFaultGuard() { media::setWriteFault(media::WriteFault::None); }
};

// The wire name of a command state, exactly as the debug provider maps it.
const char* commandStateName(platform::ShellRuntime::CommandResult::State state) {
    using State = platform::ShellRuntime::CommandResult::State;
    switch (state) {
        case State::Applied: return "applied";
        case State::SessionOnly: return "session-only";
        case State::Rejected: return "rejected";
        case State::DurabilityUncertain: return "durability-uncertain";
        case State::NoEffect: return "no-effect";
        case State::Cancelled: return "cancelled";
        case State::Expired: return "expired";
        default: return "pending";
    }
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
        CHECK(byId(els, "topbar-slot")["parentId"] == "home-root");
        CHECK(byId(els, "topbar")["parentId"] == "topbar-slot");
        CHECK(byId(els, "topbar-wordmark")["text"] == "SILO");
        CHECK(byId(els, "topbar-wordmark")["type"] == "label");
        CHECK(byId(els, "topbar-search")["text"] == "Search");
        CHECK(byId(els, "topbar-home")["text"] == "Home");
        CHECK(byId(els, "topbar-sources")["text"] == "Sources");
        CHECK(byId(els, "topbar-ether")["text"] == "Ether");
        CHECK(byId(els, "topbar")["rect"]["y"] == 56);
        CHECK(byId(els, "topbar")["rect"]["h"] == 64);
        CHECK(byId(els, "topbar")["rect"]["x"] == 88);
        CHECK(byId(els, "home-marquee-title")["parentId"] == "home-marquee");
        CHECK(byId(els, "home-marquee-title")["text"] == "");
        CHECK(byId(els, "home-marquee-synopsis")["text"] ==
              "No titles yet. Add a source to get started.");
        CHECK(byId(els, "home-add")["type"] == "button");
        CHECK(byId(els, "home-add")["text"] == "+ Add source");
        CHECK(byId(els, "home-sources").is_null());
    }
    // The managed list is one route away in the top bar, and the gate
    // describes that too.
    openSources(rt, t0);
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
    CHECK(byId(els, "topbar-slot")["parentId"] == "sources-root");
    CHECK(byId(els, "topbar")["parentId"] == "topbar-slot");
    CHECK(byId(els, "topbar-sources")["text"] == "Sources");
    CHECK(byId(els, "sources-title")["parentId"] == "sources-root");
    CHECK(byId(els, "sources-list")["parentId"] == "sources-root");
    CHECK(byId(els, "source-add")["parentId"] == "sources-list");
    CHECK(byId(els, "sources-empty")["parentId"] == "sources-list");
    CHECK(byId(els, "sources-status")["parentId"] == "sources-root");
    CHECK(byId(els, "source-add")["type"] == "button");
    CHECK(byId(els, "sources-title")["type"] == "label");
    CHECK(byId(els, "source-add")["rect"]["x"] == 88);
    CHECK(byId(els, "source-add")["rect"]["y"] == 216);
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
    REQUIRE(addSourceNow(rt, "http://host/a.mkv", t0) ==
            platform::ShellRuntime::CommandResult::State::SessionOnly);
    REQUIRE(addSourceNow(rt, "http://host/b.mkv", t0) ==
            platform::ShellRuntime::CommandResult::State::SessionOnly);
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
    addSourceNow(rt2, "http://host/a.mkv", t0);
    addSourceNow(rt2, "http://host/b.mkv", t0);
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
    // Repeated Back downs while held emit one physical Back; release is needed
    // before another press can act.
    auto back = physical.onKey(KEY_BACK, true, t0);
    REQUIRE(back.has_value());
    CHECK(*back == ui::RemoteKey::Back);
    CHECK_FALSE(physical.onKey(KEY_BACK, true, t0).has_value());
    CHECK_FALSE(physical.onKey(KEY_BACK, true, t0 + 100ms).has_value());
    CHECK_FALSE(physical.onKey(KEY_BACK, false, t0 + 120ms).has_value());
    auto back2 = physical.onKey(KEY_BACK, true, t0 + 200ms);
    REQUIRE(back2.has_value());
    CHECK(*back2 == ui::RemoteKey::Back);
    CHECK_FALSE(physical.onKey(KEY_BACK, false, t0 + 220ms).has_value());
    // The LG webOS remote reports its Back button as KEY_PREVIOUS.
    auto webosBack = physical.onKey(KEY_PREVIOUS, true, t0 + 300ms);
    REQUIRE(webosBack.has_value());
    CHECK(*webosBack == ui::RemoteKey::Back);
    CHECK_FALSE(physical.onKey(KEY_PREVIOUS, false, t0 + 320ms).has_value());
    physical.reset();
    // reset during a hold swallows both releases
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
    REQUIRE(addSourceNow(rt, "http://host/a.mkv", t0) ==
            platform::ShellRuntime::CommandResult::State::SessionOnly);
    REQUIRE(addSourceNow(rt, "http://host/b.mkv", t0) ==
            platform::ShellRuntime::CommandResult::State::SessionOnly);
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
        REQUIRE(model.save(sourcesPath.string()).status == media::StoreStatus::Ok);
    }
    const ui::FrameTime t0{};
    platform::ShellRuntime rt(t0, sourcesPath.string());
    CHECK(rt.route() == "home");
    CHECK(rt.focusedId() == "home-ra-0"); // newest saved source first
    CHECK(ui::findElement(rt.root(), "home-marquee-title") != nullptr);
    CHECK(ui::findElement(rt.root(), "topbar") != nullptr);
    {
        const auto st = rt.snapshot(0, 0);
        CHECK(st.route == "home");
        CHECK(st.focusedElement == "home-ra-0");
        CHECK(st.rails == std::vector<std::string>{"home-ra-rail"});
    }
    // The list is managed through the Sources tab; Back returns to Home's
    // content bookmark with the card still focused.
    openSources(rt, t0);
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
    CHECK(rt.focusedId() == "home-ra-0"); // the Home bookmark
    CHECK(ui::findElement(rt.root(), "home-marquee-title") != nullptr);

    // Empty home: the honest empty state and the add entry, nothing invented.
    const fs::path emptyPath = fs::temp_directory_path() / "silo-route-empty.json";
    std::ofstream(emptyPath) << "{\"version\":1,\"sources\":[],\"selected\":-1}";
    platform::ShellRuntime emptyRt(t0, emptyPath.string());
    CHECK(emptyRt.route() == "home");
    CHECK(emptyRt.focusedId() == ui::HomeScreen::kAddCardId);
    CHECK(emptyRt.snapshot(0, 0).rails.empty());
    CHECK(ui::findElement(emptyRt.root(), "home-marquee-synopsis")->text.find("Add a source") !=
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
    const ui::FrameTime t0{};
    {
        BoundSources store("add-remove");
        platform::ShellRuntime rt(t0, store.sourcesPath());
        store.bind(rt);
        CHECK(rt.route() == "home");
        CHECK(rt.focusedId() == ui::HomeScreen::kAddCardId); // no sources yet
        CHECK(addSourceNow(rt, mediaPath.string(), t0) ==
              platform::ShellRuntime::CommandResult::State::Applied);
        // Home's Recently Added rail follows the committed model.
        CHECK_FALSE(rt.snapshot(0, 0).rails.empty());
        // Refused mutations are classified, never silently ignored.
        CHECK(addSourceNow(rt, mediaPath.string(), t0) ==
              platform::ShellRuntime::CommandResult::State::Rejected);
        CHECK(addSourceNow(rt, "smb://nas/x.mkv", t0) ==
              platform::ShellRuntime::CommandResult::State::Rejected);
        CHECK(addSourceNow(rt, "http://host/b.mkv", t0) ==
              platform::ShellRuntime::CommandResult::State::Applied);
        CHECK(removeSourceNow(rt, "http://host/b.mkv", t0) ==
              platform::ShellRuntime::CommandResult::State::Applied);
        CHECK(removeSourceNow(rt, "http://host/b.mkv", t0) ==
              platform::ShellRuntime::CommandResult::State::Rejected);
        openSources(rt, t0);
        CHECK(rt.focusedId() == "source-0");

        // Survives a restart: the store holds the remaining source, so a second
        // runtime reading the same store sees the same list.
        platform::ShellRuntime reloaded(t0, store.sourcesPath());
        store.bind(reloaded);
        CHECK(reloaded.route() == "home");
        openSources(reloaded, t0);
        CHECK(reloaded.focusedId() == "source-0");
        CHECK(ui::findElement(reloaded.root(), "source-1") == nullptr);
    }
    std::error_code ec;
    fs::remove(mediaPath, ec);
}

TEST_CASE("m3 source commands are admitted, applied on the frame thread and pollable") {
    namespace fs = std::filesystem;
    const fs::path mediaPath = fs::temp_directory_path() / "silo-cmd-media.mkv";
    std::ofstream(mediaPath) << "x";
    const ui::FrameTime t0{};
    BoundSources store("cmd");
    platform::ShellRuntime rt(t0, store.sourcesPath());
    store.bind(rt);

    std::string error;
    const std::uint64_t addId =
        rt.submit(platform::ShellRuntime::CommandOp::AddSource, ui::RemoteKey::Enter,
                  mediaPath.string(), error);
    REQUIRE(addId != 0);
    // Home has no rail yet: the landing screen says the library is empty.
    CHECK(rt.snapshot(0, 0).rails.empty());
    // Admission is not application: the frame thread hands it to the worker
    // and only the worker's committed answer moves the visible list.
    std::uint64_t admittedGeneration = 0;
    CHECK(rt.completion(addId, error, admittedGeneration) ==
          platform::ShellRuntime::CommandResult::State::Pending);
    std::uint64_t generation = 0;
    for (int attempt = 0; attempt < 1000; ++attempt) {
        rt.step(t0);
        if (rt.completion(addId, error, generation) !=
            platform::ShellRuntime::CommandResult::State::Pending)
            break;
        std::this_thread::sleep_for(1ms);
    }
    CHECK(rt.snapshot(0, 0).rails == std::vector<std::string>{"home-ra-rail"});
    CHECK(rt.completion(addId, error, generation) ==
          platform::ShellRuntime::CommandResult::State::Applied);
    CHECK(fs::exists(store.sourcesPath())); // durable before reporting applied

    // A rejected command carries the reason, never a silent success.
    const std::uint64_t badId =
        rt.submit(platform::ShellRuntime::CommandOp::AddSource, ui::RemoteKey::Enter,
                  "smb://nas/x.mkv", error);
    REQUIRE(badId != 0);
    for (int attempt = 0; attempt < 1000; ++attempt) {
        if (isSettled(rt.completion(badId, error, generation))) break;
        std::this_thread::sleep_for(1ms);
        rt.step(t0);
    }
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
    for (int attempt = 0; attempt < 1000; ++attempt) {
        if (isSettled(rt.completion(lateId, error, generation))) break;
        std::this_thread::sleep_for(1ms);
        rt.step(t0);
    }
    CHECK(rt.completion(lateId, error, generation) ==
          platform::ShellRuntime::CommandResult::State::Applied);
    CHECK(rt.completion(999999, error, generation) ==
          platform::ShellRuntime::CommandResult::State::Expired);

    std::error_code ec;
    fs::remove(mediaPath, ec);
}

TEST_CASE("m3 admitted command is pending until the frame thread applies it") {
    const ui::FrameTime t0{};
    platform::ShellRuntime rt(t0); // no store bound: the mutation stays in memory
    std::string error;
    std::uint64_t generation = 0;
    const std::uint64_t id = rt.submit(platform::ShellRuntime::CommandOp::AddSource,
                                       ui::RemoteKey::Enter, "http://host/pending.mkv", error);
    REQUIRE(id != 0);
    CHECK(rt.completion(id, error, generation) ==
          platform::ShellRuntime::CommandResult::State::Pending);
    CHECK(rt.snapshot(0, 0).sources.outcome == "none"); // nothing has landed yet
    CHECK(error.empty()); // pending is not a failure claim
    rt.step(t0);
    CHECK(rt.completion(id, error, generation) ==
          platform::ShellRuntime::CommandResult::State::SessionOnly);
    CHECK(error == "session only: nothing durable was written");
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
    openSources(rt, t0);

    std::string error;
    std::uint64_t generation = 0;
    // First present the add row. An Enter admitted before this focus change
    // is intentionally stale, and would not exercise the route-generation gate.
    const std::uint64_t upId = rt.submit(platform::ShellRuntime::CommandOp::Key,
                                         ui::RemoteKey::Up, {}, error);
    REQUIRE(upId != 0);
    rt.step(t0);
    REQUIRE(rt.route() == "sources");
    REQUIRE(rt.focusedId() == ui::SourcesScreen::kAddRowId);
    REQUIRE(rt.completion(upId, error, generation) ==
            platform::ShellRuntime::CommandResult::State::Applied);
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
    CHECK(rt.completion(openId, error, generation) ==
          platform::ShellRuntime::CommandResult::State::Applied);
    CHECK(rt.completion(staleId, error, generation) ==
          platform::ShellRuntime::CommandResult::State::Cancelled);
    CHECK(error == "route changed");
    CHECK(generation != admittedGeneration); // the new route generation is published
    media::SourcesModel stored;
    REQUIRE(stored.load(sourcesPath.string(), error));
    CHECK(stored.sources().size() == 1); // the cancelled add wrote nothing
    CHECK_FALSE(rt.openSavedSource("http://host/late.mkv")); // nor a session-only source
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
        // No store bound: the mutation applies in memory and says so, which is
        // all this test needs (admission order, not durability).
        platform::ShellRuntime rt(t0);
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
                      platform::ShellRuntime::CommandResult::State::SessionOnly);
            }
        }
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
        REQUIRE(model.save(sourcesPath.string()).status == media::StoreStatus::Ok);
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
    // A state directory the process cannot write to: the store cannot land the
    // mutation, so it must never be reported applied (Astra P0.7).
    const ui::FrameTime t0{};
    BoundSources bound("denied");
    {
        std::error_code ec;
        fs::permissions(bound.root(), fs::perms::owner_read | fs::perms::owner_exec,
                        fs::perm_options::replace, ec);
    }
    platform::ShellRuntime rt(t0, bound.sourcesPath());
    bound.bind(rt);
    openSources(rt, t0);
    REQUIRE(rt.route() == "sources");
    REQUIRE(ui::findElement(rt.root(), "sources-empty") != nullptr);

    const auto direct = mutateNow(rt, platform::ShellRuntime::CommandOp::AddSource,
                                  "http://host/x.mkv", t0, nullptr);
    // Running as root defeats directory permissions; the store still answers
    // explicitly either way, so the check is on the absence of a false Applied.
    if (::geteuid() != 0) {
        CHECK(direct == platform::ShellRuntime::CommandResult::State::Rejected);
        CHECK(ui::findElement(rt.root(), "source-0") == nullptr); // model unchanged
        CHECK(ui::findElement(rt.root(), "sources-empty") != nullptr);
        CHECK(ui::findElement(rt.root(), "sources-status")->text.empty() == false);
    }
    std::error_code ec;
    fs::permissions(bound.root(), fs::perms::owner_all, fs::perm_options::replace, ec);
}

TEST_CASE("m3 a runtime with no durable path reports source mutations session-only and in /state") {
    const ui::FrameTime t0{};
    platform::ShellRuntime rt(t0); // no store bound
    CHECK(rt.route() == "home"); // the browser is the landing route, session-only

    std::string reason;
    CHECK(addSourceNow(rt, "http://host/session.mkv", t0, &reason) ==
          platform::ShellRuntime::CommandResult::State::SessionOnly);
    CHECK(reason == "session only: nothing durable was written");
    CHECK(rt.sourceStatus() == "This change is for this session only");

    // /state carries the same bit: a session-only add can never be read there
    // as stored.
    const debugapi::SourcesState sessionState = rt.snapshot(0, 0).sources;
    CHECK(sessionState.outcome == "session-only");
    CHECK_FALSE(sessionState.durable);
    CHECK(sessionState.count == 1);

    CHECK(removeSourceNow(rt, "http://host/session.mkv", t0) ==
          platform::ShellRuntime::CommandResult::State::SessionOnly);
    CHECK(rt.sourceStatus() == "This change is for this session only");
    CHECK_FALSE(rt.snapshot(0, 0).sources.durable);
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
    REQUIRE(rt.enqueue(ui::RemoteKey::Up));
    rt.step(t0);
    REQUIRE(rt.focusedId() == ui::SourcesScreen::kAddRowId);
    // Spend one frame's budget on keys that leave the presented add target
    // unchanged. The next frame's OK and Down were both admitted for Sources.
    for (int i = 0; i < platform::ShellRuntime::kMaxCommandsPerFrame; ++i)
        REQUIRE(rt.enqueue(ui::RemoteKey::Left));
    REQUIRE(rt.enqueue(ui::RemoteKey::Enter));
    std::string error;
    const std::uint64_t stale =
        rt.submit(platform::ShellRuntime::CommandOp::Key, ui::RemoteKey::Down, {}, error);
    REQUIRE(stale != 0);
    std::uint64_t generation = 0;
    rt.step(t0); // only the inert Left keys fit this frame
    REQUIRE(rt.route() == "sources");
    REQUIRE(rt.focusedId() == ui::SourcesScreen::kAddRowId);
    REQUIRE(rt.completion(stale, error, generation) ==
            platform::ShellRuntime::CommandResult::State::Pending);
    const std::uint64_t admittedGeneration = generation;
    rt.step(t0); // Enter opens the add screen and bumps the generation
    REQUIRE(rt.route() == "add-source");
    CHECK(rt.completion(stale, error, generation) ==
          platform::ShellRuntime::CommandResult::State::Cancelled);
    CHECK(error == "route changed");
    CHECK(generation != admittedGeneration);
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
    const std::string seeded = "{\"version\":1,\"sources\":[{\"uri\":\"" + mediaPath.string() +
                               "\"},{\"uri\":\"http://host/two.mkv\"}],\"selected\":0}";
    const ui::FrameTime t0{};
    BoundSources bound("retry", seeded);
    platform::ShellRuntime rt(t0, bound.sourcesPath());
    bound.bind(rt);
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
    CHECK(pressNow(rt, ui::RemoteKey::Enter, t0) ==
          platform::ShellRuntime::CommandResult::State::Applied);
    CHECK(rt.focusedId() == ui::SourcesScreen::kRetryId);
    CHECK(rt.sourceStatus().find("Still unavailable") != std::string::npos);

    // The file appears; Retry now recovers the row and closes the actions. The
    // store re-probes off this thread, so the frames after it adopt the answer.
    std::ofstream(mediaPath) << "x";
    CHECK(pressNow(rt, ui::RemoteKey::Enter, t0) ==
          platform::ShellRuntime::CommandResult::State::Applied);
    CHECK(rt.focusedId() == "source-0");
    CHECK(rt.sourceStatus().empty());
    REQUIRE(rt.enqueue(ui::RemoteKey::Enter));
    rt.step(t0);
    const auto open = rt.takePendingOpen();
    REQUIRE(open.has_value());
    CHECK(open->uri == mediaPath.string());
    std::error_code ec;
    fs::remove(mediaPath, ec);
}

TEST_CASE("m3 an unavailable source is removed from the remote, durably") {
    const ui::FrameTime t0{};
    BoundSources bound("remove", "{\"version\":1,\"sources\":"
                                 "[{\"uri\":\"/nonexistent/silo-gone.mkv\"},"
                                 "{\"uri\":\"http://host/two.mkv\"}],\"selected\":0}");
    platform::ShellRuntime rt(t0, bound.sourcesPath());
    bound.bind(rt);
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
    for (int attempt = 0; attempt < 1000; ++attempt) {
        if (isSettled(rt.completion(removeId, error, generation))) break;
        std::this_thread::sleep_for(1ms);
        rt.step(t0);
    }
    CHECK(rt.completion(removeId, error, generation) ==
          platform::ShellRuntime::CommandResult::State::Applied);
    CHECK(rt.snapshot(0, 0).sources.durable); // /state carries the durability bit
    CHECK(rt.focusedId() == "source-0"); // the remaining row took its place
    CHECK(ui::findElement(rt.root(), "source-1") == nullptr);

    // The removal is durable, not just visible.
    media::SourcesModel reloaded;
    REQUIRE(reloaded.load(bound.sourcesPath(), error));
    REQUIRE(reloaded.sources().size() == 1);
    CHECK(reloaded.sources()[0].uri == "http://host/two.mkv");
}

TEST_CASE("m3 adding a source focuses the new row so one Enter opens it") {
    namespace fs = std::filesystem;
    const ui::FrameTime t0{};
    BoundSources bound("add-focus");
    platform::ShellRuntime rt(t0, bound.sourcesPath());
    bound.bind(rt);
    // Empty Home: the add entry is what it lands on.
    CHECK(rt.route() == "home");
    CHECK(rt.focusedId() == ui::HomeScreen::kAddCardId);
    CHECK(addSourceNow(rt, "http://host/one.mkv", t0) ==
          platform::ShellRuntime::CommandResult::State::Applied);
    // The list focuses the row that was just added, so one Enter after opening
    // the list opens it (this is what the device batch presses).
    openSources(rt, t0);
    CHECK(rt.focusedId() == "source-0");
    REQUIRE(rt.enqueue(ui::RemoteKey::Enter));
    rt.step(t0);
    const auto open = rt.takePendingOpen();
    REQUIRE(open.has_value());
    CHECK(open->uri == "http://host/one.mkv");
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
    REQUIRE(addSourceNow(rt, link, t0) ==
            platform::ShellRuntime::CommandResult::State::SessionOnly);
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

TEST_CASE("m3 a source mutation never writes on the frame thread") {
    const ui::FrameTime t0{};
    BoundSources bound("no-frame-write");
    platform::ShellRuntime rt(t0, bound.sourcesPath());
    bound.bind(rt);

    std::string error;
    std::uint64_t generation = 0;
    std::uint64_t id = 0;
    {
        // Two barriers of 100 ms each: a write performed on this thread would
        // have to wait for both before the step returned.
        StoreFaultGuard slow(media::WriteFault::SlowBarrier, 100);
        id = rt.submit(platform::ShellRuntime::CommandOp::AddSource, ui::RemoteKey::Enter,
                       "http://host/slow.mkv", error);
        REQUIRE(id != 0);
        const auto started = std::chrono::steady_clock::now();
        rt.step(t0);
        const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::steady_clock::now() - started)
                                   .count();
        // The frame handed the mutation to the worker and moved on: it did not
        // fsync, rename or wait for either.
        CHECK(elapsedMs < 150);
        CHECK(rt.completion(id, error, generation) ==
              platform::ShellRuntime::CommandResult::State::Pending);

        for (int attempt = 0; attempt < 3000; ++attempt) {
            if (isSettled(rt.completion(id, error, generation))) break;
            std::this_thread::sleep_for(2ms);
            rt.step(t0);
        }
        CHECK(rt.completion(id, error, generation) ==
              platform::ShellRuntime::CommandResult::State::Applied);
    }
    // The worker's own write landed: the file holds the source, and the visible
    // list and /state agree with it.
    media::SourcesModel onDisk;
    REQUIRE(onDisk.load(bound.sourcesPath(), error));
    REQUIRE(onDisk.sources().size() == 1);
    CHECK(onDisk.sources()[0].uri == "http://host/slow.mkv");
    CHECK(rt.snapshot(0, 0).sources.durable);
    openSources(rt, t0);
    REQUIRE(ui::findElement(rt.root(), "source-0") != nullptr);
}

TEST_CASE("m3 a post-rename fsync failure is durability-uncertain, adopts the disk state and blocks the next write") {
    const ui::FrameTime t0{};
    BoundSources bound("uncertain");
    platform::ShellRuntime rt(t0, bound.sourcesPath());
    bound.bind(rt);

    std::string error;
    CHECK(addSourceNow(rt, "http://host/a.mkv", t0, &error) ==
          platform::ShellRuntime::CommandResult::State::Applied);

    std::string reason;
    {
        // The rename lands and its directory barrier fails: the file already
        // lists B, so the outcome and the visible list must agree with the disk.
        StoreFaultGuard fault(media::WriteFault::AfterRename);
        CHECK(addSourceNow(rt, "http://host/b.mkv", t0, &reason) ==
              platform::ShellRuntime::CommandResult::State::DurabilityUncertain);
    }
    CHECK_FALSE(reason.empty());

    // /state publishes that same fact with no durability claimed.
    const debugapi::SourcesState state = rt.snapshot(0, 0).sources;
    CHECK(state.outcome == "durability-uncertain");
    CHECK_FALSE(state.durable);
    CHECK(state.count == 2);

    // The visible list is the state the store was re-read to hold - not the
    // older list, which is what let the next add destroy a landed change.
    openSources(rt, t0);
    REQUIRE(ui::findElement(rt.root(), "source-1") != nullptr);
    CHECK(ui::findElement(rt.root(), "source-1")->text.find("b.mkv") != std::string::npos);
    media::SourcesModel onDisk;
    REQUIRE(onDisk.load(bound.sourcesPath(), error));
    REQUIRE(onDisk.sources().size() == 2);
    CHECK(onDisk.sources()[1].uri == "http://host/b.mkv");

    // An uncertain store blocks the next write instead of replacing the file
    // that is already there.
    std::string blockedReason;
    CHECK(addSourceNow(rt, "http://host/c.mkv", t0, &blockedReason) ==
          platform::ShellRuntime::CommandResult::State::Rejected);
    CHECK(blockedReason.find("durability-uncertain") != std::string::npos);
    media::SourcesModel stillTwo;
    REQUIRE(stillTwo.load(bound.sourcesPath(), error));
    CHECK(stillTwo.sources().size() == 2);

    // Reconciled by the worker's verification step; writes apply again.
    bound.worker().flush();
    CHECK(addSourceNow(rt, "http://host/c.mkv", t0) ==
          platform::ShellRuntime::CommandResult::State::Applied);
    media::SourcesModel finalDisk;
    REQUIRE(finalDisk.load(bound.sourcesPath(), error));
    REQUIRE(finalDisk.sources().size() == 3);
    CHECK(finalDisk.sources()[2].uri == "http://host/c.mkv");
    CHECK(rt.snapshot(0, 0).sources.count == 3);
    CHECK(rt.snapshot(0, 0).sources.durable);
}

TEST_CASE("m3 a session-only add is never serialized as durable") {
    const ui::FrameTime t0{};
    platform::ShellRuntime rt(t0); // no store bound
    debugapi::Server srv;
    srv.publishState(rt.snapshot(0, 0));
    srv.setSourceHandler([&rt](const std::string& uri, bool add) {
        debugapi::Server::CommandAck ack;
        ack.id = rt.submit(add ? platform::ShellRuntime::CommandOp::AddSource
                               : platform::ShellRuntime::CommandOp::RemoveSource,
                           ui::RemoteKey::Enter, uri, ack.error);
        ack.accepted = ack.id != 0;
        return ack;
    });
    srv.setCommandLookup([&rt](std::uint64_t id) -> std::string {
        std::string error;
        std::uint64_t generation = 0;
        const auto state = rt.completion(id, error, generation);
        return nlohmann::json{{"id", id},
                              {"state", commandStateName(state)},
                              {"error", error},
                              {"routeGeneration", generation}}
            .dump();
    });
    REQUIRE(srv.start(testConfig()));
    httplib::Client cli("127.0.0.1", srv.port());
    cli.set_default_headers({{"Authorization", "Bearer t"}});

    auto res = cli.Post("/sources", R"({"url":"http://host/session.mkv"})", "application/json");
    REQUIRE(res);
    REQUIRE(res->status == 202);
    const std::uint64_t id = json::parse(res->body).value("id", 0);
    REQUIRE(id != 0);
    // Still pending: admission is not application.
    res = cli.Get(("/commands/" + std::to_string(id)).c_str());
    REQUIRE(res);
    CHECK(json::parse(res->body).value("state", "") == "pending");
    rt.step(t0);
    srv.publishState(rt.snapshot(0, 0));

    // The durable bit is false in both serialized answers: the HTTP command
    // result and /state can never certify this add as stored.
    res = cli.Get(("/commands/" + std::to_string(id)).c_str());
    REQUIRE(res);
    const json command = json::parse(res->body);
    CHECK(command.value("state", "") == "session-only");
    REQUIRE(command.contains("durable"));
    CHECK(command["durable"] == false);

    res = cli.Get("/state");
    REQUIRE(res);
    const json state = json::parse(res->body)["sources"];
    CHECK(state.value("outcome", "") == "session-only");
    CHECK(state["durable"] == false);
    CHECK(state.value("count", 0) == 1);
    srv.stop();
}

TEST_CASE("m3 a refused player key is not reported as applied") {
    const ui::FrameTime t0{};
    platform::ShellRuntime rt(t0);
    REQUIRE(addSourceNow(rt, "http://host/a.mkv", t0) ==
            platform::ShellRuntime::CommandResult::State::SessionOnly);
    openSources(rt, t0);

    // The player consumes every key while it owns the input; refusing one is a
    // result of its own, never an applied command.
    bool refuse = false;
    rt.setPlayerInput([&refuse](ui::RemoteKey key, ui::FrameTime) {
        if (refuse) return platform::KeyResult::refused("Seek refused");
        if (key == ui::RemoteKey::Enter) return platform::KeyResult::applied();
        return platform::KeyResult(false); // not ours: the screen below owns it
    });

    std::string error;
    std::uint64_t generation = 0;
    const std::uint64_t appliedId =
        rt.submit(platform::ShellRuntime::CommandOp::Key, ui::RemoteKey::Enter, {}, error);
    REQUIRE(appliedId != 0);
    rt.step(t0);
    CHECK(rt.completion(appliedId, error, generation) ==
          platform::ShellRuntime::CommandResult::State::Applied);

    refuse = true;
    const std::uint64_t refusedId =
        rt.submit(platform::ShellRuntime::CommandOp::Key, ui::RemoteKey::Right, {}, error);
    REQUIRE(refusedId != 0);
    rt.step(t0);
    CHECK(rt.completion(refusedId, error, generation) ==
          platform::ShellRuntime::CommandResult::State::NoEffect);
    CHECK(error == "Seek refused");
    // The refusal changed nothing: the list still holds the one source.
    CHECK(rt.snapshot(0, 0).sources.count == 1);
    CHECK(ui::findElement(rt.root(), "source-0") != nullptr);
}

// A saved position belongs to an opaque link id. Two links that render the same
// (a signed URL redacts its query) must never be interchangeable: this is the
// bug where Continue Watching opened a different release from the same text.
TEST_CASE("m3 continued watching resolves the exact saved link, never a lookalike") {
    BoundSources store("lookalike");
    const ui::FrameTime t0{};
    platform::ShellRuntime rt(t0, store.sourcesPath());
    store.bind(rt);
    const std::string first = "http://host/movie.mkv?id=111&sig=aaa";
    const std::string second = "http://host/movie.mkv?id=222&sig=bbb";
    REQUIRE(addSourceNow(rt, first, t0) == platform::ShellRuntime::CommandResult::State::Applied);
    REQUIRE(addSourceNow(rt, second, t0) == platform::ShellRuntime::CommandResult::State::Applied);
    // Both render identically; only their ids differ.
    REQUIRE(media::redactUri(first) == media::redactUri(second));

    auto library = std::make_shared<media::LibraryStore>();
    const std::string id = "media-2";
    library->recordProgress(id, "Movie", media::redactUri(second),
                            media::IdentityStrength::Verified, 600'000'000'000LL,
                            7200'000'000'000LL, 1000,
                            media::sourceIdFor(second));
    rt.setLibrary(library);

    // Detail for the watched item offers exactly the link it was watched from.
    REQUIRE(openFromHome(rt, "home-cw-0", t0));
    REQUIRE(pressNow(rt, ui::RemoteKey::Enter, t0) ==
            platform::ShellRuntime::CommandResult::State::Applied);
    const auto pending = rt.takePendingOpen();
    REQUIRE(pending.has_value());
    CHECK(pending->uri == second);
    CHECK(pending->sourceId == media::sourceIdFor(second));

    // The lookalike is not a version of this item.
    REQUIRE(openFromHome(rt, "home-cw-0", t0));
    REQUIRE(pressNow(rt, ui::RemoteKey::Enter, t0) ==
            platform::ShellRuntime::CommandResult::State::Applied);
    const auto again = rt.takePendingOpen();
    REQUIRE(again.has_value());
    CHECK(again->uri != first);
}

TEST_CASE("m3 an ambiguous legacy record resumes nothing instead of guessing") {
    BoundSources store("ambiguous");
    const ui::FrameTime t0{};
    platform::ShellRuntime rt(t0, store.sourcesPath());
    store.bind(rt);
    const std::string first = "http://host/movie.mkv?id=111&sig=aaa";
    const std::string second = "http://host/movie.mkv?id=222&sig=bbb";
    REQUIRE(addSourceNow(rt, first, t0) == platform::ShellRuntime::CommandResult::State::Applied);
    REQUIRE(addSourceNow(rt, second, t0) == platform::ShellRuntime::CommandResult::State::Applied);

    auto library = std::make_shared<media::LibraryStore>();
    // Written before per-link ids existed: the record names only a redacted path
    // that two saved links share.
    library->recordProgress("legacy", "Movie", media::redactUri(first),
                            media::IdentityStrength::Verified, 600'000'000'000LL,
                            7200'000'000'000LL, 1000);
    rt.setLibrary(library);
    REQUIRE(openFromHome(rt, "home-cw-0", t0));
    // No open is offered and Enter on the detail opens nothing.
    pressNow(rt, ui::RemoteKey::Enter, t0);
    CHECK_FALSE(rt.takePendingOpen().has_value());
    const std::string problem = [&] {
        for (const auto& e : rt.snapshot(0, 0).elements) {
            if (e.id == "detail-resume") return e.text;
        }
        return std::string();
    }();
    CHECK(problem.find("look identical") != std::string::npos);
}

TEST_CASE("m3 a deleted link leaves history that names the obstruction") {
    BoundSources store("deleted");
    const ui::FrameTime t0{};
    platform::ShellRuntime rt(t0, store.sourcesPath());
    store.bind(rt);
    const std::string uri = "http://host/movie.mkv?id=333&sig=ccc";
    REQUIRE(addSourceNow(rt, uri, t0) == platform::ShellRuntime::CommandResult::State::Applied);

    auto library = std::make_shared<media::LibraryStore>();
    library->recordProgress("gone", "Movie", media::redactUri(uri),
                            media::IdentityStrength::Verified, 60'000'000'000LL,
                            7200'000'000'000LL, 1000, media::sourceIdFor(uri));
    rt.setLibrary(library);
    REQUIRE(removeSourceNow(rt, uri, t0) == platform::ShellRuntime::CommandResult::State::Applied);
    REQUIRE(openFromHome(rt, "home-cw-0", t0));
    pressNow(rt, ui::RemoteKey::Enter, t0);
    CHECK_FALSE(rt.takePendingOpen().has_value());
    bool named = false;
    for (const auto& e : rt.snapshot(0, 0).elements)
        if (e.id == "detail-resume" && e.text.find("no longer saved") != std::string::npos)
            named = true;
    CHECK(named);
}

namespace {

// Opens Search from the root top bar (the only Search action in P0-1).
bool enterSearchFromHome(platform::ShellRuntime& rt, ui::FrameTime now) {
    if (rt.route() == "search") return true;
    if (rt.route() != "home" && rt.route() != "sources") return false;
    focusTopBarItem(rt, "topbar-search", now);
    REQUIRE(pressNow(rt, ui::RemoteKey::Enter, now) ==
            platform::ShellRuntime::CommandResult::State::Applied);
    return rt.route() == "search";
}

// From the Search screen's landing key ('a' at row 0, column 0) to the
// permanent Results key: four Downs to Space, three Rights to Results.
void focusSearchResultsKey(platform::ShellRuntime& rt, ui::FrameTime now) {
    for (int i = 0; i < 4; ++i) pressNow(rt, ui::RemoteKey::Down, now);
    for (int i = 0; i < 3; ++i) pressNow(rt, ui::RemoteKey::Right, now);
    REQUIRE(rt.focusedId() == std::string(ui::SearchScreen::kResultsKeyId));
}

std::string elementTextIn(const platform::ShellRuntime& rt, const std::string& id) {
    const ui::Element* e = ui::findElement(rt.root(), id);
    return e ? e->text : std::string();
}

} // namespace

TEST_CASE("m3 search is one move from home and back returns to the origin") {
    const ui::FrameTime t0{};
    platform::ShellRuntime rt(t0);
    REQUIRE(rt.route() == "home");
    CHECK(rt.focusedId() == ui::HomeScreen::kAddCardId);
    const ui::Element* card = ui::findElement(rt.root(), "topbar-search");
    REQUIRE(card != nullptr);
    CHECK(card->text == "Search");
    CHECK(card->focusable);
    CHECK(card->visible);

    // Up from the empty Home Add entry enters the bar on selected Home; Left
    // reaches the Search action. Enter pushes Search and Back restores that
    // exact bar action.
    REQUIRE(pressNow(rt, ui::RemoteKey::Up, t0) ==
            platform::ShellRuntime::CommandResult::State::Applied);
    CHECK(rt.focusedId() == "topbar-home");
    REQUIRE(pressNow(rt, ui::RemoteKey::Left, t0) ==
            platform::ShellRuntime::CommandResult::State::Applied);
    CHECK(rt.focusedId() == "topbar-search");
    REQUIRE(pressNow(rt, ui::RemoteKey::Enter, t0) ==
            platform::ShellRuntime::CommandResult::State::Applied);
    CHECK(rt.route() == "search");
    CHECK(rt.snapshot(0, 0).route == "search");
    CHECK(ui::findElement(rt.root(), "topbar") == nullptr); // pushed route: no bar
    CHECK(rt.focusedId().rfind("search-key-", 0) == 0);
    REQUIRE(pressNow(rt, ui::RemoteKey::Back, t0) ==
            platform::ShellRuntime::CommandResult::State::Applied);
    CHECK(rt.route() == "home");
    CHECK(rt.focusedId() == "topbar-search");

    // Opened from Detail, Back returns to Detail rather than a hard-coded Home.
    namespace fs = std::filesystem;
    const fs::path sourcesPath = fs::temp_directory_path() / "silo-search-origin.json";
    std::ofstream(sourcesPath) << "{\"version\":1,\"sources\":[{\"uri\":\"http://host/one.mkv\"}]}";
    platform::ShellRuntime detailRt(t0, sourcesPath.string());
    REQUIRE(detailRt.route() == "home");
    REQUIRE(detailRt.focusedId() == "home-ra-0");
    REQUIRE(pressNow(detailRt, ui::RemoteKey::Enter, t0) ==
            platform::ShellRuntime::CommandResult::State::Applied);
    REQUIRE(detailRt.route() == "detail");
    REQUIRE(detailRt.openSearch());
    CHECK(detailRt.route() == "search");
    REQUIRE(pressNow(detailRt, ui::RemoteKey::Back, t0) ==
            platform::ShellRuntime::CommandResult::State::Applied);
    CHECK(detailRt.route() == "detail");
    CHECK(ui::findElement(detailRt.root(), "detail-title") != nullptr);
    std::error_code ec;
    fs::remove(sourcesPath, ec);
}

TEST_CASE("m3 search selection opens the exact saved source by its uri, never a lookalike") {
    BoundSources store("search-exact");
    const ui::FrameTime t0{};
    platform::ShellRuntime rt(t0, store.sourcesPath());
    store.bind(rt);
    const std::string first = "http://host/movie.mkv?id=111&sig=aaa";
    const std::string second = "http://host/movie.mkv?id=222&sig=bbb";
    REQUIRE(addSourceNow(rt, first, t0) ==
            platform::ShellRuntime::CommandResult::State::Applied);
    REQUIRE(addSourceNow(rt, second, t0) ==
            platform::ShellRuntime::CommandResult::State::Applied);
    REQUIRE(enterSearchFromHome(rt, t0));

    std::string error;
    REQUIRE(rt.commitSearchText("movie", error));
    CHECK(error.empty());
    CHECK(elementTextIn(rt, "search-query").find("movie") != std::string::npos);
    focusSearchResultsKey(rt, t0);
    REQUIRE(pressNow(rt, ui::RemoteKey::Enter, t0) ==
            platform::ShellRuntime::CommandResult::State::Applied); // first result focused
    REQUIRE(rt.focusedId().rfind("search-result-", 0) == 0);
    REQUIRE(pressNow(rt, ui::RemoteKey::Down, t0) ==
            platform::ShellRuntime::CommandResult::State::Applied);
    REQUIRE(pressNow(rt, ui::RemoteKey::Enter, t0) ==
            platform::ShellRuntime::CommandResult::State::Applied);
    const auto opened = rt.takePendingOpen();
    REQUIRE(opened.has_value());
    CHECK(opened->uri == second);
    CHECK(opened->uri != first);
    CHECK(opened->sourceId == media::sourceIdFor(second));
    CHECK_FALSE(rt.takePendingOpen().has_value());
}

TEST_CASE("m3 search library result opens its Detail and Back twice returns to the search") {
    const ui::FrameTime t0{};
    platform::ShellRuntime rt(t0);
    auto library = std::make_shared<media::LibraryStore>();
    library->recordProgress("lib-1", "Library Film", "http://host/film.mkv",
                            media::IdentityStrength::Verified, 600'000'000'000LL,
                            7200'000'000'000LL, 1000, media::sourceIdFor("http://host/film.mkv"));
    rt.setLibrary(library);
    REQUIRE(enterSearchFromHome(rt, t0));
    std::string error;
    REQUIRE(rt.commitSearchText("library", error));
    focusSearchResultsKey(rt, t0);
    REQUIRE(pressNow(rt, ui::RemoteKey::Enter, t0) ==
            platform::ShellRuntime::CommandResult::State::Applied);
    REQUIRE(pressNow(rt, ui::RemoteKey::Enter, t0) ==
            platform::ShellRuntime::CommandResult::State::Applied);
    CHECK(rt.route() == "detail");
    CHECK(elementTextIn(rt, "detail-title") == "Library Film");
    // Detail -> Search -> Home: both return anchors hold.
    REQUIRE(pressNow(rt, ui::RemoteKey::Back, t0) ==
            platform::ShellRuntime::CommandResult::State::Applied);
    CHECK(rt.route() == "search");
    CHECK(elementTextIn(rt, "search-query").find("library") != std::string::npos);
    REQUIRE(pressNow(rt, ui::RemoteKey::Back, t0) ==
            platform::ShellRuntime::CommandResult::State::Applied);
    CHECK(rt.route() == "home");
}

TEST_CASE("m3 search commits platform text intact or refuses it visibly") {
    const ui::FrameTime t0{};
    platform::ShellRuntime rt(t0);
    REQUIRE(enterSearchFromHome(rt, t0));
    std::string error = "stale";
    REQUIRE(rt.commitSearchText("Caf\xC3\xA9", error));
    CHECK(error.empty());
    CHECK(elementTextIn(rt, "search-query") ==
          std::string("Caf\xC3\xA9") + ui::TextEntry::kCaretMark);
    const std::string bad = std::string("bad\xFF", 4);
    error.clear();
    CHECK_FALSE(rt.commitSearchText(bad, error));
    CHECK_FALSE(error.empty());
    CHECK(elementTextIn(rt, "search-error") == error);
    CHECK(elementTextIn(rt, "search-query") ==
          std::string("Caf\xC3\xA9") + ui::TextEntry::kCaretMark);

    // The adapter is a Search-route input path only.
    REQUIRE(pressNow(rt, ui::RemoteKey::Back, t0) ==
            platform::ShellRuntime::CommandResult::State::Applied);
    CHECK(rt.route() == "home");
    error.clear();
    CHECK_FALSE(rt.commitSearchText("x", error));
    CHECK(error == "Search is not open");
}

TEST_CASE("m3 Home reaches the Ether settings route and Save updates the session") {
    const ui::FrameTime t0{};
    platform::ShellRuntime rt(t0);
    REQUIRE(rt.route() == "home");
    CHECK(rt.etherProfileScope() == "local-only");
    const ui::Element* etherButton = ui::findElement(rt.root(), "topbar-ether");
    REQUIRE(etherButton != nullptr);
    CHECK(etherButton->text == "Ether");
    CHECK(etherButton->focusable);
    CHECK(elementTextIn(rt, "topbar-ether-status") == "not configured");
    CHECK(elementTextIn(rt, "home-ether-status") ==
          "Ether: not configured (base URL is empty)");

    // Top bar Home -> Sources -> Ether action pushes settings.
    focusTopBarItem(rt, "topbar-ether", t0);
    REQUIRE(pressNow(rt, ui::RemoteKey::Enter, t0) ==
            platform::ShellRuntime::CommandResult::State::Applied);
    CHECK(rt.route() == "ether-settings");
    CHECK(ui::findElement(rt.root(), "topbar") == nullptr);
    CHECK(rt.focusedId() == "ether-settings-url");

    // Cancel returns to the exact bar action that opened it.
    REQUIRE(pressNow(rt, ui::RemoteKey::Back, t0) ==
            platform::ShellRuntime::CommandResult::State::Applied);
    CHECK(rt.route() == "home");
    CHECK(rt.focusedId() == "topbar-ether");

    // Submit through the route calls the persistence sink (no network here).
    bool saved = false;
    ether::EtherSettings savedSettings;
    rt.setEtherSettingsSink([&](const ether::EtherSettings& settings) {
        saved = true;
        savedSettings = settings;
    });
    ether::EtherSettings initial;
    initial.baseUrl = "http://127.0.0.1:1";
    initial.token = "route-token";
    rt.setEtherSession(ether::EtherSession(ether::Transport{}, initial));
    focusTopBarItem(rt, "topbar-ether", t0);
    REQUIRE(rt.focusedId() == "topbar-ether");
    REQUIRE(pressNow(rt, ui::RemoteKey::Enter, t0) ==
            platform::ShellRuntime::CommandResult::State::Applied);
    REQUIRE(rt.route() == "ether-settings");
    REQUIRE(pressNow(rt, ui::RemoteKey::Down, t0) ==
            platform::ShellRuntime::CommandResult::State::Applied); // token
    REQUIRE(pressNow(rt, ui::RemoteKey::Down, t0) ==
            platform::ShellRuntime::CommandResult::State::Applied); // save
    REQUIRE(rt.focusedId() == "ether-settings-save");
    REQUIRE(pressNow(rt, ui::RemoteKey::Enter, t0) ==
            platform::ShellRuntime::CommandResult::State::Applied);
    CHECK(rt.route() == "home");
    CHECK(rt.focusedId() == "topbar-ether");
    CHECK(saved);
    CHECK(savedSettings.baseUrl == "http://127.0.0.1:1");
    CHECK(savedSettings.token == "route-token");
    CHECK(rt.etherProfileScope().find("http://127.0.0.1:1") != std::string::npos);
}

TEST_CASE("m4 debug text command fills the active ether field on the frame thread") {
    const ui::FrameTime t0{};
    platform::ShellRuntime rt(t0);
    focusTopBarItem(rt, "topbar-ether", t0);
    REQUIRE(pressNow(rt, ui::RemoteKey::Enter, t0) ==
            platform::ShellRuntime::CommandResult::State::Applied);
    REQUIRE(rt.route() == "ether-settings");
    REQUIRE(rt.focusedId() == "ether-settings-url");

    std::string error;
    const std::uint64_t notEditing = rt.submitText("https://host:8090", true, error);
    REQUIRE(notEditing != 0);
    rt.step(t0);
    CHECK(rt.completion(notEditing).state ==
          platform::ShellRuntime::CommandResult::State::Rejected);
    CHECK(rt.completion(notEditing).error == "no text field is active");

    REQUIRE(pressNow(rt, ui::RemoteKey::Enter, t0) ==
            platform::ShellRuntime::CommandResult::State::Applied); // edit URL
    const std::uint64_t urlId = rt.submitText("https://host:8090", true, error);
    REQUIRE(urlId != 0);
    rt.step(t0);
    CHECK(rt.completion(urlId).state == platform::ShellRuntime::CommandResult::State::Applied);
    CHECK(rt.focusedId() == "ether-settings-url");
    CHECK(elementTextIn(rt, "ether-settings-url-value") == "https://host:8090");

    REQUIRE(pressNow(rt, ui::RemoteKey::Down, t0) ==
            platform::ShellRuntime::CommandResult::State::Applied); // token
    REQUIRE(pressNow(rt, ui::RemoteKey::Enter, t0) ==
            platform::ShellRuntime::CommandResult::State::Applied); // edit token
    const std::uint64_t tokenId = rt.submitText("tok-42", true, error);
    REQUIRE(tokenId != 0);
    rt.step(t0);
    CHECK(rt.completion(tokenId).state == platform::ShellRuntime::CommandResult::State::Applied);
    CHECK(rt.focusedId() == "ether-settings-token");
    CHECK(elementTextIn(rt, "ether-settings-token-value") == "******");

    CHECK(rt.submitText(std::string(ui::TextEntry::kMaxLength + 1, 'x'), false, error) == 0);
    CHECK(error == "text too long");
}

TEST_CASE("m4 Ether settings save runs off-frame with visible pending then applies") {
    namespace fs = std::filesystem;
    static int counter = 0;
    const fs::path dir = fs::temp_directory_path() /
                         ("silo-ether-save-" + std::to_string(::getpid()) + "-" +
                          std::to_string(++counter));
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    const fs::path file = dir / "ether.json";
    const ui::FrameTime t0{};

    platform::ShellRuntime rt(t0);
    rt.setEtherSettingsPersistence(file.string());
    bool applied = false;
    ether::EtherSettings appliedSettings;
    rt.setEtherSettingsSink([&](const ether::EtherSettings& settings) {
        applied = true;
        appliedSettings = settings;
    });
    ether::EtherSettings initial;
    initial.baseUrl = "http://127.0.0.1:1";
    initial.token = "route-token";
    rt.setEtherSession(ether::EtherSession(ether::Transport{}, initial));
    focusTopBarItem(rt, "topbar-ether", t0);
    REQUIRE(pressNow(rt, ui::RemoteKey::Enter, t0) ==
            platform::ShellRuntime::CommandResult::State::Applied);
    REQUIRE(rt.route() == "ether-settings");
    REQUIRE(pressNow(rt, ui::RemoteKey::Down, t0) ==
            platform::ShellRuntime::CommandResult::State::Applied); // token
    REQUIRE(pressNow(rt, ui::RemoteKey::Down, t0) ==
            platform::ShellRuntime::CommandResult::State::Applied); // save
    REQUIRE(rt.focusedId() == "ether-settings-save");

    {
        StoreFaultGuard slow(media::WriteFault::SlowBarrier, 200);
        const auto started = std::chrono::steady_clock::now();
        REQUIRE(pressNow(rt, ui::RemoteKey::Enter, t0) ==
                platform::ShellRuntime::CommandResult::State::Applied);
        const auto elapsed = std::chrono::steady_clock::now() - started;
        CHECK(elapsed < 150ms); // the 400 ms disk write is on the writer thread
        CHECK(rt.route() == "home");
        CHECK(rt.etherSettingsSaveStatus().state ==
              platform::EtherSettingsSaveState::Saving);
        CHECK(elementTextIn(rt, "home-ether-save-status").find("Saving") != std::string::npos);
        CHECK_FALSE(applied);
        CHECK_FALSE(fs::exists(file));

        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (rt.etherSettingsSaveStatus().state ==
                   platform::EtherSettingsSaveState::Saving &&
               std::chrono::steady_clock::now() < deadline) {
            rt.step(t0);
            std::this_thread::sleep_for(5ms);
        }
    }
    CHECK(rt.etherSettingsSaveStatus().state ==
          platform::EtherSettingsSaveState::Saved);
    CHECK(elementTextIn(rt, "home-ether-save-status") == "Ether settings saved");
    CHECK(applied);
    CHECK(appliedSettings.baseUrl == "http://127.0.0.1:1");
    CHECK(appliedSettings.token == "route-token");
    CHECK(rt.etherProfileScope().find("http://127.0.0.1:1") != std::string::npos);
    ether::EtherSettings defaults;
    const ether::SettingsLoad loaded = ether::loadSettingsFile(file.string(), defaults);
    REQUIRE(loaded.ok);
    CHECK(loaded.present);
    CHECK(loaded.settings.baseUrl == "http://127.0.0.1:1");
    CHECK(loaded.settings.token == "route-token");
    fs::remove_all(dir, ec);
}

TEST_CASE("m4 failed Ether settings save is visible and does not apply or overwrite") {
    namespace fs = std::filesystem;
    static int counter = 0;
    const fs::path dir = fs::temp_directory_path() /
                         ("silo-ether-fail-" + std::to_string(::getpid()) + "-" +
                          std::to_string(++counter));
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    const fs::path file = dir / "ether.json";
    const ui::FrameTime t0{};

    auto saveThroughUi = [&](platform::ShellRuntime& rt) {
        focusTopBarItem(rt, "topbar-ether", t0);
        REQUIRE(pressNow(rt, ui::RemoteKey::Enter, t0) ==
                platform::ShellRuntime::CommandResult::State::Applied);
        REQUIRE(rt.route() == "ether-settings");
        REQUIRE(pressNow(rt, ui::RemoteKey::Down, t0) ==
                platform::ShellRuntime::CommandResult::State::Applied);
        REQUIRE(pressNow(rt, ui::RemoteKey::Down, t0) ==
                platform::ShellRuntime::CommandResult::State::Applied);
        REQUIRE(rt.focusedId() == "ether-settings-save");
        REQUIRE(pressNow(rt, ui::RemoteKey::Enter, t0) ==
                platform::ShellRuntime::CommandResult::State::Applied);
        CHECK(rt.route() == "home");
    };
    auto waitSettled = [&](platform::ShellRuntime& rt) {
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (rt.etherSettingsSaveStatus().state ==
                   platform::EtherSettingsSaveState::Saving &&
               std::chrono::steady_clock::now() < deadline) {
            rt.step(t0);
            std::this_thread::sleep_for(5ms);
        }
    };

    SUBCASE("write failure keeps the old settings and surfaces the error") {
        platform::ShellRuntime rt(t0);
        rt.setEtherSettingsPersistence(file.string());
        bool applied = false;
        rt.setEtherSettingsSink([&](const ether::EtherSettings&) { applied = true; });
        ether::EtherSettings initial;
        initial.baseUrl = "http://127.0.0.1:1";
        initial.token = "old-token";
        rt.setEtherSession(ether::EtherSession(ether::Transport{}, initial));
        const std::string oldScope = rt.etherProfileScope();

        StoreFaultGuard fault(media::WriteFault::BeforeRename);
        saveThroughUi(rt);
        CHECK(rt.etherSettingsSaveStatus().state ==
              platform::EtherSettingsSaveState::Saving);
        waitSettled(rt);
        CHECK(rt.etherSettingsSaveStatus().state ==
              platform::EtherSettingsSaveState::Failed);
        CHECK_FALSE(rt.etherSettingsSaveStatus().error.empty());
        const std::string text = elementTextIn(rt, "home-ether-save-status");
        CHECK(text.find("not saved") != std::string::npos);
        CHECK(text.find("old-token") == std::string::npos);
        CHECK_FALSE(applied);
        CHECK(rt.etherProfileScope() == oldScope);
        CHECK_FALSE(fs::exists(file));
    }

    SUBCASE("corrupt existing settings file is never overwritten") {
        const std::string corrupt = "{ this is not valid json";
        {
            std::ofstream out(file);
            out << corrupt;
        }
        platform::ShellRuntime rt(t0);
        rt.setEtherSettingsPersistence(file.string());
        bool applied = false;
        rt.setEtherSettingsSink([&](const ether::EtherSettings&) { applied = true; });
        ether::EtherSettings initial;
        initial.baseUrl = "http://127.0.0.1:1";
        initial.token = "old-token";
        rt.setEtherSession(ether::EtherSession(ether::Transport{}, initial));
        const std::string oldScope = rt.etherProfileScope();

        saveThroughUi(rt);
        waitSettled(rt);
        CHECK(rt.etherSettingsSaveStatus().state ==
              platform::EtherSettingsSaveState::Failed);
        CHECK(rt.etherSettingsSaveStatus().error.find("refusing to overwrite") !=
              std::string::npos);
        CHECK(elementTextIn(rt, "home-ether-save-status").find("not saved") !=
              std::string::npos);
        CHECK_FALSE(applied);
        CHECK(rt.etherProfileScope() == oldScope);
        std::ostringstream body;
        body << std::ifstream(file).rdbuf();
        CHECK(body.str() == corrupt);
    }

    SUBCASE("no durable state directory applies in memory and shows a session-only warning") {
        platform::ShellRuntime rt(t0);
        rt.setEtherSettingsPersistence("");
        bool applied = false;
        rt.setEtherSettingsSink([&](const ether::EtherSettings&) { applied = true; });
        ether::EtherSettings initial;
        initial.baseUrl = "http://127.0.0.1:1";
        initial.token = "old-token";
        rt.setEtherSession(ether::EtherSession(ether::Transport{}, initial));

        saveThroughUi(rt);
        waitSettled(rt);
        CHECK(rt.etherSettingsSaveStatus().state ==
              platform::EtherSettingsSaveState::SessionOnly);
        CHECK(applied);
        const std::string text = elementTextIn(rt, "home-ether-save-status");
        CHECK(text.find("session only") != std::string::npos);
        CHECK(text.find("not saved") != std::string::npos);
    }

    fs::remove_all(dir, ec);
}

TEST_CASE("m3 Back on the landing Home route requests the exit flow") {
    const ui::FrameTime t0{};
    platform::ShellRuntime rt(t0);
    CHECK(rt.route() == "home");
    CHECK_FALSE(rt.exitRequested());

    // A sheet route dismisses Back without asking the process to exit.
    REQUIRE(pressNow(rt, ui::RemoteKey::Enter, t0) ==
            platform::ShellRuntime::CommandResult::State::Applied);
    REQUIRE(rt.route() == "add-source");
    REQUIRE(pressNow(rt, ui::RemoteKey::Back, t0) ==
            platform::ShellRuntime::CommandResult::State::Applied);
    CHECK(rt.route() == "home");
    CHECK_FALSE(rt.exitRequested());

    REQUIRE(pressNow(rt, ui::RemoteKey::Back, t0) ==
            platform::ShellRuntime::CommandResult::State::Applied);
    CHECK(rt.exitRequested());
    CHECK(rt.route() == "home");
}

TEST_CASE("m3 Home Exit confirmation: Cancel restores focus, Confirm proceeds once") {
    const ui::FrameTime t0{};
    platform::ShellRuntime rt(t0);
    REQUIRE(rt.route() == "home");
    const std::string focusBefore = rt.focusedId();
    REQUIRE_FALSE(rt.exitConfirmationPending());
    REQUIRE_FALSE(rt.exitConfirmed());
    REQUIRE_FALSE(rt.exitRequested());

    // Back on Home opens the native confirmation focused on Cancel; the route
    // and underlying focus are not changed while it is open.
    REQUIRE(pressNow(rt, ui::RemoteKey::Back, t0) ==
            platform::ShellRuntime::CommandResult::State::Applied);
    CHECK(rt.exitConfirmationPending());
    CHECK(rt.exitRequested());
    CHECK_FALSE(rt.exitConfirmed());
    CHECK(rt.route() == "home");
    CHECK(rt.focusedId() == "exit-confirm-cancel");
    CHECK(rt.snapshot(0, 0).elements.front().id == "exit-confirm-root");

    // Cancel (Back or the Cancel button) returns to the app with focus intact.
    REQUIRE(pressNow(rt, ui::RemoteKey::Back, t0) ==
            platform::ShellRuntime::CommandResult::State::Applied);
    CHECK_FALSE(rt.exitConfirmationPending());
    CHECK_FALSE(rt.exitRequested());
    CHECK_FALSE(rt.exitConfirmed());
    CHECK(rt.route() == "home");
    CHECK(rt.focusedId() == focusBefore);

    // Open again, move to Exit and confirm: the decision is reported once.
    REQUIRE(pressNow(rt, ui::RemoteKey::Back, t0) ==
            platform::ShellRuntime::CommandResult::State::Applied);
    REQUIRE(pressNow(rt, ui::RemoteKey::Down, t0) ==
            platform::ShellRuntime::CommandResult::State::Applied);
    CHECK(rt.focusedId() == "exit-confirm-exit");
    REQUIRE(pressNow(rt, ui::RemoteKey::Enter, t0) ==
            platform::ShellRuntime::CommandResult::State::Applied);
    CHECK_FALSE(rt.exitConfirmationPending());
    CHECK(rt.exitConfirmed());
    CHECK(rt.exitRequested());
    CHECK(rt.route() == "home");
    // A later Back cannot reopen the prompt after the one-way exit decision.
    REQUIRE(pressNow(rt, ui::RemoteKey::Back, t0) ==
            platform::ShellRuntime::CommandResult::State::Applied);
    CHECK_FALSE(rt.exitConfirmationPending());
    CHECK(rt.exitConfirmed());
}

TEST_CASE("m3 setLibrary with the same committed pointer refreshes nothing") {
    const ui::FrameTime t0{};
    int evidenceCalls = 0;
    platform::PlayerBinding binding;
    binding.evidence = [&evidenceCalls] {
        return nlohmann::json{{"refresh", ++evidenceCalls}}.dump();
    };
    platform::Application app(std::make_unique<platform::ShellRuntime>(t0), binding);
    const int afterConstruct = evidenceCalls;

    auto library = std::make_shared<media::LibraryStore>();
    const std::string uri = "http://host/movie.mkv";
    library->recordProgress("cw-1", "Movie", media::redactUri(uri),
                            media::IdentityStrength::Verified, 600'000'000'000LL,
                            7200'000'000'000LL, 1000, media::sourceIdFor(uri));
    app.setLibrary(library);
    REQUIRE(evidenceCalls == afterConstruct + 1); // a changed pointer refreshes
    const int afterCommit = evidenceCalls;
    const std::vector<std::string> rails = app.snapshot().state.rails;
    REQUIRE(rails == std::vector<std::string>{"home-cw-rail"});

    // The same shared_ptr is the same committed snapshot: no snapshot refresh
    // and no Home re-render.
    app.setLibrary(library);
    CHECK(evidenceCalls == afterCommit);
    CHECK(app.snapshot().state.rails == rails);

    // A genuinely new committed pointer is still adopted.
    app.setLibrary(std::make_shared<media::LibraryStore>());
    CHECK(evidenceCalls == afterCommit + 1);
}

TEST_CASE("m3 /state republishes the state-store diagnostic unchanged") {
    debugapi::State st;
    st.stateStore.durable = false;
    st.stateStore.reason = "session-only";
    st.stateStore.candidates = {"app-data: ok", "var-palm: cannot create: Permission denied"};
    debugapi::Server srv;
    srv.publishState(st);
    REQUIRE(srv.start(testConfig()));
    httplib::Client cli("127.0.0.1", srv.port());
    cli.set_default_headers({{"Authorization", "Bearer t"}});
    auto res = cli.Get("/state");
    REQUIRE(res);
    const json first = json::parse(res->body)["stateStore"];
    CHECK(first["durable"] == false);
    CHECK(first["reason"] == "session-only");
    CHECK(first["candidates"] ==
          json::array({"app-data: ok", "var-palm: cannot create: Permission denied"}));
    // Two publications of the same state answer the same candidate list.
    srv.publishState(st);
    res = cli.Get("/state");
    REQUIRE(res);
    CHECK(json::parse(res->body)["stateStore"]["candidates"] == first["candidates"]);
    srv.stop();
}

TEST_CASE("p0-1 root top bar focus order, dim state, Bookmarks and Back chain") {
    namespace fs = std::filesystem;
    const fs::path sourcesPath = fs::temp_directory_path() / "silo-p0-topbar.json";
    std::ofstream(sourcesPath)
        << "{\"version\":1,\"sources\":[{\"uri\":\"http://host/one.mkv\"}],\"selected\":0}";
    const ui::FrameTime t0{};
    platform::ShellRuntime rt(t0, sourcesPath.string());
    REQUIRE(rt.route() == "home");
    REQUIRE(rt.focusedId() == "home-ra-0");

    const ui::Element* topbar = ui::findElement(rt.root(), "topbar");
    REQUIRE(topbar != nullptr);
    CHECK(topbar->rect == ui::Rect{88, 56, 1744, 64});
    const ui::Element* wordmark = ui::findElement(rt.root(), "topbar-wordmark");
    REQUIRE(wordmark != nullptr);
    CHECK(wordmark->text == "SILO");
    CHECK_FALSE(wordmark->focusable);
    const auto dimBackground = topbar->style.background;
    REQUIRE(dimBackground.has_value());
    CHECK(*dimBackground == ui::theme::topBarDimmed());
    CHECK(ui::findElement(rt.root(), "home-hero") == nullptr);
    CHECK(ui::validateElementIds(rt.root()));

    // Focus order: Up enters the selected Home tab; Left/Right walk the bar
    // without wrapping and the bar paints its normal (undimmed) surface.
    REQUIRE(pressNow(rt, ui::RemoteKey::Up, t0) ==
            platform::ShellRuntime::CommandResult::State::Applied);
    CHECK(rt.focusedId() == "topbar-home");
    topbar = ui::findElement(rt.root(), "topbar");
    REQUIRE(topbar != nullptr);
    CHECK(topbar->style.background == ui::theme::topBarNormal());
    const std::string marqueeBefore =
        ui::findElement(rt.root(), "home-marquee-title")->text;
    CHECK(pressNow(rt, ui::RemoteKey::Left, t0) ==
          platform::ShellRuntime::CommandResult::State::Applied);
    CHECK(rt.focusedId() == "topbar-search");
    CHECK(pressNow(rt, ui::RemoteKey::Left, t0) ==
          platform::ShellRuntime::CommandResult::State::Applied);
    CHECK(rt.focusedId() == "topbar-search"); // clamps
    for (const char* expected : {"topbar-home", "topbar-sources", "topbar-ether"}) {
        REQUIRE(pressNow(rt, ui::RemoteKey::Right, t0) ==
                platform::ShellRuntime::CommandResult::State::Applied);
        CHECK(rt.focusedId() == expected);
    }
    REQUIRE(pressNow(rt, ui::RemoteKey::Right, t0) ==
            platform::ShellRuntime::CommandResult::State::Applied);
    CHECK(rt.focusedId() == "topbar-ether"); // clamps
    // The marquee retained its last preview while focus was in the bar.
    CHECK(ui::findElement(rt.root(), "home-marquee-title")->text == marqueeBefore);

    // Down returns to the Home content bookmark.
    REQUIRE(pressNow(rt, ui::RemoteKey::Up, t0) ==
            platform::ShellRuntime::CommandResult::State::Applied);
    focusTopBarItem(rt, "topbar-home", t0);
    REQUIRE(pressNow(rt, ui::RemoteKey::Down, t0) ==
            platform::ShellRuntime::CommandResult::State::Applied);
    CHECK(rt.focusedId() == "home-ra-0");

    // Sources root: Enter switches in place; Up from the first content row
    // returns to the selected Sources tab; Back returns to the Home bookmark.
    focusTopBarItem(rt, "topbar-sources", t0);
    REQUIRE(pressNow(rt, ui::RemoteKey::Enter, t0) ==
            platform::ShellRuntime::CommandResult::State::Applied);
    CHECK(rt.route() == "sources");
    CHECK(rt.focusedId() == "topbar-sources");
    CHECK(ui::findElement(rt.root(), "topbar") != nullptr);
    REQUIRE(pressNow(rt, ui::RemoteKey::Down, t0) ==
            platform::ShellRuntime::CommandResult::State::Applied);
    CHECK(rt.focusedId() == "source-0");
    REQUIRE(pressNow(rt, ui::RemoteKey::Up, t0) ==
            platform::ShellRuntime::CommandResult::State::Applied);
    CHECK(rt.focusedId() == "source-add");
    REQUIRE(pressNow(rt, ui::RemoteKey::Up, t0) ==
            platform::ShellRuntime::CommandResult::State::Applied);
    CHECK(rt.focusedId() == "topbar-sources");
    REQUIRE(pressNow(rt, ui::RemoteKey::Back, t0) ==
            platform::ShellRuntime::CommandResult::State::Applied);
    CHECK(rt.route() == "home");
    CHECK(rt.focusedId() == "home-ra-0");

    // Pushed Search has no top bar and Back restores the invoking bar action.
    focusTopBarItem(rt, "topbar-search", t0);
    REQUIRE(pressNow(rt, ui::RemoteKey::Enter, t0) ==
            platform::ShellRuntime::CommandResult::State::Applied);
    CHECK(rt.route() == "search");
    CHECK(ui::findElement(rt.root(), "topbar") == nullptr);
    REQUIRE(pressNow(rt, ui::RemoteKey::Back, t0) ==
            platform::ShellRuntime::CommandResult::State::Applied);
    CHECK(rt.route() == "home");
    CHECK(rt.focusedId() == "topbar-search");

    // Back on Home (bar focused or not) requests platform exit.
    focusTopBarItem(rt, "topbar-home", t0);
    REQUIRE(pressNow(rt, ui::RemoteKey::Back, t0) ==
            platform::ShellRuntime::CommandResult::State::Applied);
    CHECK(rt.exitRequested());
    CHECK(rt.route() == "home");
    std::error_code ec;
    fs::remove(sourcesPath, ec);
}

TEST_CASE("p0-2 Home marquee follows focus and is retained while the bar is focused") {
    namespace fs = std::filesystem;
    const fs::path sourcesPath = fs::temp_directory_path() / "silo-p0-marquee.json";
    std::ofstream(sourcesPath)
        << "{\"version\":1,\"sources\":[{\"uri\":\"http://host/one.mkv\"},"
           "{\"uri\":\"http://host/two.mkv\"}],\"selected\":1}";
    const ui::FrameTime t0{};
    platform::ShellRuntime rt(t0, sourcesPath.string());
    REQUIRE(rt.focusedId() == "home-ra-0");
    const std::string first = ui::findElement(rt.root(), "home-marquee-title")->text;
    CHECK_FALSE(first.empty());
    REQUIRE(pressNow(rt, ui::RemoteKey::Right, t0) ==
            platform::ShellRuntime::CommandResult::State::Applied);
    CHECK(rt.focusedId() == "home-ra-1");
    const std::string second = ui::findElement(rt.root(), "home-marquee-title")->text;
    CHECK(second != first);
    REQUIRE(pressNow(rt, ui::RemoteKey::Up, t0) ==
            platform::ShellRuntime::CommandResult::State::Applied);
    CHECK(rt.focusedId() == "topbar-home");
    CHECK(ui::findElement(rt.root(), "home-marquee-title")->text == second);
    CHECK_FALSE(ui::findElement(rt.root(), "home-marquee")->focusable);
    std::error_code ec;
    fs::remove(sourcesPath, ec);
}

TEST_CASE("p0-7 Detail offers Resume only for an offerable checkpoint and keeps Start Over") {
    namespace fs = std::filesystem;
    const fs::path sourcesPath = fs::temp_directory_path() / "silo-p0-resume.json";
    const std::string uri = "http://host/film.mkv";
    std::ofstream(sourcesPath) << "{\"version\":1,\"sources\":[{\"uri\":\"" << uri
                               << "\"}],\"selected\":0}";
    const ui::FrameTime t0{};
    platform::ShellRuntime rt(t0, sourcesPath.string());
    auto library = std::make_shared<media::LibraryStore>();
    // Below Application::kResumeOfferMinNs (10 s): not offerable.
    library->recordProgress("film", "Film", media::redactUri(uri),
                            media::IdentityStrength::Verified, 5'000'000'000LL,
                            100LL * 60'000'000'000LL, 1000);
    rt.setLibrary(library);
    REQUIRE(rt.focusedId() == "home-cw-0");
    REQUIRE(pressNow(rt, ui::RemoteKey::Enter, t0) ==
            platform::ShellRuntime::CommandResult::State::Applied);
    REQUIRE(rt.route() == "detail");
    CHECK(elementTextIn(rt, "detail-resume") == "No resume point");
    CHECK(elementTextIn(rt, "detail-play") == "Play");
    CHECK(ui::findElement(rt.root(), "detail-start-over") == nullptr);
    REQUIRE(pressNow(rt, ui::RemoteKey::Back, t0) ==
            platform::ShellRuntime::CommandResult::State::Applied);
    REQUIRE(rt.route() == "home");

    // 41:12 verified, unwatched: offerable; label uses H:MM:SS and Start Over
    // sits beside Play without any direct-to-resume shortcut.
    auto offered = std::make_shared<media::LibraryStore>();
    offered->recordProgress("film", "Film", media::redactUri(uri),
                            media::IdentityStrength::Verified,
                            41LL * 60'000'000'000LL + 12LL * 1'000'000'000LL,
                            100LL * 60'000'000'000LL, 2000);
    rt.setLibrary(offered);
    REQUIRE(rt.focusedId() == "home-cw-0");
    REQUIRE(pressNow(rt, ui::RemoteKey::Enter, t0) ==
            platform::ShellRuntime::CommandResult::State::Applied);
    REQUIRE(rt.route() == "detail");
    CHECK(elementTextIn(rt, "detail-play") == "Resume 0:41:12");
    REQUIRE(ui::findElement(rt.root(), "detail-start-over") != nullptr);
    REQUIRE(pressNow(rt, ui::RemoteKey::Right, t0) ==
            platform::ShellRuntime::CommandResult::State::Applied);
    CHECK(rt.focusedId() == "detail-start-over");
    REQUIRE(pressNow(rt, ui::RemoteKey::Enter, t0) ==
            platform::ShellRuntime::CommandResult::State::Applied);
    const auto started = rt.takePendingOpen();
    REQUIRE(started.has_value());
    CHECK(started->uri == uri);
    std::error_code ec;
    fs::remove(sourcesPath, ec);
}


TEST_CASE("m3 armed removal cannot retarget when an earlier row disappears") {
    namespace fs = std::filesystem;
    const std::string a = "/nonexistent/silo-arm-a.mkv";
    const std::string b = "/nonexistent/silo-arm-b.mkv";
    const std::string c = "http://host/c.mkv";
    const std::string seeded = "{\"version\":1,\"sources\":[{\"uri\":\"" + a +
                               "\"},{\"uri\":\"" + b + "\"},{\"uri\":\"" + c + "\"}],\"selected\":1}";
    const ui::FrameTime t0{};
    BoundSources bound("arm-shift", seeded);
    platform::ShellRuntime rt(t0, bound.sourcesPath());
    bound.bind(rt);
    openSources(rt, t0);
    REQUIRE(rt.focusedId() == "source-1");
    // Arm recovery on the second row (b). It is unavailable.
    REQUIRE(rt.enqueue(ui::RemoteKey::Enter));
    rt.step(t0);
    REQUIRE(rt.focusedId() == std::string(ui::SourcesScreen::kRetryId));
    REQUIRE(ui::findElement(rt.root(), ui::SourcesScreen::kRemoveId) != nullptr);

    // Remove the earlier row a through the committed store; the armed action
    // stays bound to b, which shifts to row 0. c is now row 1.
    CHECK(mutateNow(rt, platform::ShellRuntime::CommandOp::RemoveSource, a, t0) ==
          platform::ShellRuntime::CommandResult::State::Applied);
    REQUIRE(rt.focusedId() == std::string(ui::SourcesScreen::kRetryId));
    CHECK(ui::findElement(rt.root(), "source-0")->text.find("b.mkv") != std::string::npos);

    // Choose Remove on the still-armed confirmation: it deletes b, not c.
    REQUIRE(rt.enqueue(ui::RemoteKey::Down));
    rt.step(t0);
    REQUIRE(rt.focusedId() == std::string(ui::SourcesScreen::kRemoveId));
    REQUIRE(pressNow(rt, ui::RemoteKey::Enter, t0) ==
            platform::ShellRuntime::CommandResult::State::Applied);
    media::SourcesModel reloaded;
    std::string error;
    REQUIRE(reloaded.load(bound.sourcesPath(), error));
    REQUIRE(reloaded.sources().size() == 1);
    CHECK(reloaded.sources()[0].uri == c);
    CHECK(ui::findElement(rt.root(), "source-0") != nullptr);
    CHECK(ui::findElement(rt.root(), "source-0")->text == c);
}

TEST_CASE("m3 a refused source add keeps the form, draft and reason on Home origin") {
    namespace fs = std::filesystem;
    const ui::FrameTime t0{};
    BoundSources bound("add-form-fail");
    platform::ShellRuntime rt(t0, bound.sourcesPath());
    bound.bind(rt);
    REQUIRE(rt.route() == "home");
    REQUIRE(rt.focusedId() == std::string(ui::HomeScreen::kAddCardId));
    REQUIRE(rt.enqueue(ui::RemoteKey::Enter));
    rt.step(t0);
    REQUIRE(rt.route() == "add-source");

    // Type "/a": syntactically a valid absolute path, but the store rejects it
    // because no such file exists. Remote-only scan over the text grid.
    const auto pressKey = [&](ui::RemoteKey key) {
        REQUIRE(rt.enqueue(key));
        rt.step(t0);
    };
    const auto focusKey = [&](const std::string& id) {
        for (int i = 0; i < 6; ++i) pressKey(ui::RemoteKey::Up);
        for (int row = 0; row < 3; ++row) {
            for (int c = 0; c < ui::TextEntry::kColumns; ++c) pressKey(ui::RemoteKey::Left);
            for (int col = 0; col < ui::TextEntry::kColumns; ++col) {
                if (rt.focusedId() == id) return true;
                pressKey(ui::RemoteKey::Right);
            }
            if (row + 1 < 3) pressKey(ui::RemoteKey::Down);
        }
        return rt.focusedId() == id;
    };
    const auto typeChar = [&](char c) {
        const std::string id = std::string("text-entry-key-") + c;
        const std::string toggle = (c >= 'a' && c <= 'z') ? "text-entry-key-shift"
                                                          : "text-entry-key-symbols";
        for (int i = 0; i < 3 && ui::findElement(rt.root(), id) == nullptr; ++i) {
            REQUIRE(focusKey(toggle));
            pressKey(ui::RemoteKey::Enter);
        }
        REQUIRE(ui::findElement(rt.root(), id) != nullptr);
        REQUIRE(focusKey(id));
        pressKey(ui::RemoteKey::Enter);
    };
    typeChar('/');
    typeChar('a');
    for (int i = 0; i < 5 && rt.focusedId() != "add-source-save"; ++i)
        pressKey(ui::RemoteKey::Down);
    REQUIRE(rt.focusedId() == "add-source-save");
    const std::string before = ui::findElement(rt.root(), "text-entry-value")->text;

    REQUIRE(pressNow(rt, ui::RemoteKey::Enter, t0) ==
            platform::ShellRuntime::CommandResult::State::Rejected);
    // The invoker form is still on screen, the typed draft is intact, and the
    // failure reason is legible without leaving the exact invoker.
    CHECK(rt.route() == "add-source");
    REQUIRE(ui::findElement(rt.root(), "text-entry-value") != nullptr);
    CHECK(ui::findElement(rt.root(), "text-entry-value")->text == before);
    CHECK(before.find("/a") != std::string::npos);
    REQUIRE(ui::findElement(rt.root(), "add-source-status") != nullptr);
    CHECK(ui::findElement(rt.root(), "add-source-status")->text.find("Could not add") !=
          std::string::npos);
    CHECK(ui::findElement(rt.root(), "add-source-status")->text.find("not available") !=
          std::string::npos);
    CHECK(rt.focusedId() == "add-source-save");
}

TEST_CASE("m3 stale Detail does not offer a source removed by a newer commit") {
    const ui::FrameTime t0{};
    const std::string gone = "http://host/gone.mkv";
    const std::string kept = "http://host/kept.mkv";
    BoundSources bound("detail-stale",
                       "{\"version\":1,\"sources\":[{\"uri\":\"" + gone +
                           "\"},{\"uri\":\"" + kept + "\"}],\"selected\":1}");
    platform::ShellRuntime rt(t0, bound.sourcesPath());
    bound.bind(rt);
    REQUIRE(rt.route() == "home");
    // Recently Added is newest first: kept is card 0, gone is card 1.
    REQUIRE(rt.focusedId() == "home-ra-0");
    REQUIRE(rt.enqueue(ui::RemoteKey::Right));
    rt.step(t0);
    REQUIRE(rt.focusedId() == "home-ra-1");
    REQUIRE(rt.enqueue(ui::RemoteKey::Enter));
    rt.step(t0);
    REQUIRE(rt.route() == "detail");
    const std::string goneRow = ui::VersionPicker::rowIdFor(media::sourceIdFor(gone));
    REQUIRE(ui::findElement(rt.root(), "detail-play") != nullptr);
    REQUIRE(ui::findElement(rt.root(), goneRow) == nullptr);
    REQUIRE(rt.enqueue(ui::RemoteKey::Down));
    rt.step(t0);
    REQUIRE(rt.enqueue(ui::RemoteKey::Enter));
    rt.step(t0);
    REQUIRE(ui::findElement(rt.root(), goneRow) != nullptr);

    // The source this Detail describes is removed while the route stays open.
    REQUIRE(mutateNow(rt, platform::ShellRuntime::CommandOp::RemoveSource, gone, t0) ==
            platform::ShellRuntime::CommandResult::State::Applied);
    CHECK(rt.route() == "detail");
    REQUIRE(ui::findElement(rt.root(), goneRow) == nullptr);
    CHECK(rt.focusedId() == "versions-back");
    REQUIRE(rt.enqueue(ui::RemoteKey::Back));
    rt.step(t0);
    CHECK(ui::findElement(rt.root(), "detail-play") == nullptr);
    REQUIRE(ui::findElement(rt.root(), "detail-resume") != nullptr);
    CHECK(ui::findElement(rt.root(), "detail-resume")->text.find("no longer saved") !=
          std::string::npos);
    // Enter cannot play the removed source.
    REQUIRE(rt.enqueue(ui::RemoteKey::Enter));
    rt.step(t0);
    CHECK_FALSE(rt.takePendingOpen().has_value());
}
