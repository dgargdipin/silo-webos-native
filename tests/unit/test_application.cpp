#include <doctest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "media/library_store.hpp"
#include "media/sources_model.hpp"
#include "platform/application.hpp"

// The frame-owned application service: one command FIFO for physical and debug
// input, the pending-open lifecycle (window wait, probing, cancellation) and
// the player's input and transport. A recording binding stands in for
// media::PlayerSession, so the controller is exercised without media I/O.

using namespace std::chrono_literals;
using nlohmann::json;
using platform::AppCommand;
using platform::Application;
using platform::PlayerBinding;
using platform::ShellRuntime;
using platform::WindowState;

namespace {

constexpr ui::FrameTime kStart{};
// The exported plane a device reports once Wayland exported the window.
const WindowState kReady{true, "win-7"};

// One registered, available source: the Sources screen must be able to open it.
std::filesystem::path sourcesWithOneMedia(const std::string& name) {
    namespace fs = std::filesystem;
    const fs::path media = fs::temp_directory_path() / ("silo-app-" + name + ".mkv");
    std::ofstream(media) << "x";
    const fs::path list = fs::temp_directory_path() / ("silo-app-" + name + ".json");
    media::SourcesModel model;
    std::string error;
    REQUIRE(model.add(media.string(), error));
    REQUIRE(model.save(list.string(), error));
    return list;
}

void removeSources(const std::filesystem::path& list) {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::remove(fs::path(list).replace_extension(".mkv"), ec);
    fs::remove(list, ec);
}

// Recording binding: every call the controller makes is observed, and each
// answer is scripted per test.
struct StubPlayer {
    PlayerBinding::OpenState openState = PlayerBinding::OpenState::Opened;
    PlayerBinding::OpenState pollState = PlayerBinding::OpenState::Opened;
    bool active = true;
    bool paused = false;
    std::string evidence = "{}";
    std::vector<std::string> calls;
    int opens = 0;
    int stopCalls = 0;
    std::int64_t seekTarget = -1;
    // The probe's inventory and the durable facts of the source: both are
    // facts the controller may read, never decide for itself.
    platform::ProbeFacts probeFacts;
    platform::ResumeFacts resumeData;
    int startCalls = 0;
    std::int64_t startPositionNs = -1;
    int seekChapterIndex = -1;
    // The observed position the HUD reports (chapter maths reads it).
    std::int64_t positionNs = 60'000'000'000LL;

    PlayerBinding binding() {
        PlayerBinding b;
        b.open = [this](const std::string& uri, const std::string&, std::string& error) {
            ++opens;
            calls.push_back("open");
            if (openState == PlayerBinding::OpenState::Failed) error = "probe refused";
            return openState;
        };
        b.poll = [this](std::string& error) {
            calls.push_back("poll");
            if (pollState == PlayerBinding::OpenState::Failed) error = "probe refused";
            return pollState;
        };
        b.probe = [this] {
            calls.push_back("probe");
            return probeFacts;
        };
        b.start = [this](std::int64_t startNs, std::string&) {
            calls.push_back("start");
            ++startCalls;
            startPositionNs = startNs;
            return true;
        };
        b.seekChapter = [this](int index, std::string&) {
            calls.push_back("chapter");
            seekChapterIndex = index;
            return true;
        };
        b.resumeFacts = [this](const std::string&) {
            calls.push_back("resumeFacts");
            return resumeData;
        };
        b.pause = [this](std::string&) {
            calls.push_back("pause");
            paused = true;
            return true;
        };
        b.resume = [this](std::string&) {
            calls.push_back("resume");
            paused = false;
            return true;
        };
        b.stop = [this](std::string&) {
            calls.push_back("stop");
            ++stopCalls;
            active = false;
            return true;
        };
        b.seekTo = [this](std::int64_t targetNs, std::string&) {
            calls.push_back("seek");
            seekTarget = targetNs;
            return true;
        };
        b.active = [this] { return active; };
        b.hudModel = [this] {
            ui::PlayerHudModel model;
            model.title = "Fixture";
            model.paused = paused;
            model.positionNs = positionNs;
            model.durationNs = 600'000'000'000LL;
            return model;
        };
        b.evidence = [this] { return evidence; };
        return b;
    }
};

const std::string* elementText(const platform::AppSnapshot& snapshot, const std::string& id) {
    for (const debugapi::Element& e : snapshot.state.elements)
        if (e.id == id) return &e.text;
    return nullptr;
}

// The production shape of the open: the probe publishes its inventory and
// waits for the start decision instead of playing immediately.
void awaitStartDecision(StubPlayer& player) {
    player.openState = PlayerBinding::OpenState::Probing;
    player.pollState = PlayerBinding::OpenState::AwaitingStartDecision;
}

// Opens the selected source and drives it to the start decision.
void probeAttempt(Application& app, StubPlayer& player) {
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Enter, {}}).accepted);
    app.step(kStart, kReady);              // open() admits the probe
    app.step(kStart + 16ms, kReady);       // poll() reports the inventory
    REQUIRE_FALSE(app.snapshot().state.route.empty());
}

// Opens the selected source and asserts the attempt owns the plane.
void openAttempt(Application& app, StubPlayer& player) {
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Enter, {}}).accepted);
    app.step(kStart, kReady);
    REQUIRE(player.opens == 1);
    REQUIRE(app.hud() != nullptr);
    REQUIRE(app.snapshot().playerOwnsSurface);
    CHECK(app.snapshot().state.route == "player");
}

} // namespace

TEST_CASE("physical and debug keys share one command order") {
    const auto list = sourcesWithOneMedia("order");
    StubPlayer player;
    Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
    openAttempt(app, player);
    // The physical remote enters the FIFO at id 2, the debug API at id 3: one
    // sequence, one application order, one pollable id per key.
    REQUIRE(app.enqueue(ui::RemoteKey::Enter)); // physical: pause
    const platform::CommandAck debug = app.submit({AppCommand::Kind::Key, ui::RemoteKey::Enter, {}});
    REQUIRE(debug.accepted); // debug: resume
    CHECK(debug.id == 3);
    // Admitted, not executed: both are pending until the frame thread runs.
    CHECK(app.completion(2).state == ShellRuntime::CommandResult::State::Pending);
    CHECK(app.completion(3).state == ShellRuntime::CommandResult::State::Pending);
    app.step(kStart, kReady);
    CHECK(app.completion(2).state == ShellRuntime::CommandResult::State::Applied);
    CHECK(app.completion(3).state == ShellRuntime::CommandResult::State::Applied);
    // Application order is admission order: Enter then Enter is pause, resume.
    REQUIRE(player.calls.size() == 3);
    CHECK(player.calls[0] == "open");
    CHECK(player.calls[1] == "pause");
    CHECK(player.calls[2] == "resume");
    removeSources(list);
}

TEST_CASE("Back cancels an open awaiting the exported window") {
    const auto list = sourcesWithOneMedia("await");
    StubPlayer player;
    Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Enter, {}}).accepted);
    app.step(kStart, WindowState{false, ""}); // no plane yet: the open waits
    CHECK(player.opens == 0);
    CHECK(elementText(app.snapshot(), "sources-status") != nullptr);
    // Physical Back cancels the wait before any attempt exists.
    REQUIRE(app.enqueue(ui::RemoteKey::Back));
    app.step(kStart + 16ms, WindowState{false, ""});
    CHECK(player.opens == 0);
    CHECK(app.snapshot().state.route == "sources");
    // The plane appears later: a cancelled open must not start on it.
    app.step(kStart + 32ms, kReady);
    CHECK(player.opens == 0);
    CHECK(player.stopCalls == 0); // nothing was started, so nothing to stop
    CHECK(app.hud() == nullptr);
    CHECK(app.snapshot().state.route == "sources");
    removeSources(list);
}

TEST_CASE("Back cancels probing and cannot reopen on a late result") {
    const auto list = sourcesWithOneMedia("probe");
    StubPlayer player;
    player.openState = PlayerBinding::OpenState::Probing;
    player.pollState = PlayerBinding::OpenState::Probing;
    Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
    openAttempt(app, player);
    // The probe is still running: it owns the plane, nothing is playing yet.
    CHECK(player.calls.back() == "open");
    // Back abandons the probing attempt instead of leaving the player.
    REQUIRE(app.enqueue(ui::RemoteKey::Back));
    app.step(kStart + 16ms, kReady);
    CHECK(player.stopCalls == 1);
    CHECK(app.hud() == nullptr);
    CHECK(app.snapshot().state.route == "sources");
    // The abandoned probe answers anyway (late Opened): it cannot revive the
    // attempt and it cannot open a second one.
    player.pollState = PlayerBinding::OpenState::Opened;
    player.active = true;
    app.step(kStart + 32ms, kReady);
    CHECK(app.hud() == nullptr);
    CHECK(app.snapshot().state.route == "sources");
    CHECK(player.opens == 1);
    CHECK_FALSE(app.snapshot().playerOwnsSurface);
    removeSources(list);
}

TEST_CASE("player Enter reaches HUD and transport") {
    const auto list = sourcesWithOneMedia("transport");
    StubPlayer player;
    Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
    openAttempt(app, player);
    // The HUD is the player's input target, focused on the transport.
    REQUIRE(app.hud() != nullptr);
    CHECK(app.hud()->focusedId() == "player-hud-play");
    CHECK(app.snapshot().state.focusedElement == "player-hud-play");
    // Enter activates the focused control: the transport, not the list.
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Enter, {}}).accepted);
    app.step(kStart, kReady);
    CHECK(player.calls.back() == "pause");
    CHECK(player.paused);
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Enter, {}}).accepted);
    app.step(kStart, kReady);
    CHECK(player.calls.back() == "resume");
    CHECK_FALSE(player.paused);
    // Up reaches the timeline and Right seeks through it.
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Up, {}}).accepted);
    app.step(kStart, kReady);
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Right, {}}).accepted);
    app.step(kStart, kReady);
    CHECK(player.calls.back() == "seek");
    CHECK(player.seekTarget == 70'000'000'000LL); // observed position + 10s step
    // Back closes the chrome first, then leaves playback.
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Back, {}}).accepted);
    app.step(kStart, kReady);
    CHECK_FALSE(app.hud()->visible());
    CHECK(player.stopCalls == 0);
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Back, {}}).accepted);
    app.step(kStart, kReady);
    CHECK(player.stopCalls == 1);
    CHECK(app.hud() == nullptr);
    CHECK(app.snapshot().state.route == "sources");
    removeSources(list);
}

TEST_CASE("terminal evidence survives return to Sources") {
    const auto list = sourcesWithOneMedia("evidence");
    StubPlayer player;
    Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
    openAttempt(app, player);
    player.evidence = json{{"schemaVersion", 1},
                           {"session", {{"attempt", 4},
                                        {"phase", "terminal"},
                                        {"outcome", "naturalEnd"},
                                        {"cleanup", "succeeded"}}}}
                          .dump();
    // The attempt ends on its own: the plane is released, the record is not.
    player.active = false;
    app.step(kStart + 16ms, kReady);
    CHECK(app.hud() == nullptr);
    CHECK_FALSE(app.snapshot().playerOwnsSurface);
    CHECK(app.snapshot().state.route == "sources");
    const json retained = json::parse(app.snapshot().state.player);
    CHECK(retained["session"]["attempt"] == 4);
    CHECK(retained["session"]["phase"] == "terminal");
    CHECK(retained["session"]["cleanup"] == "succeeded");
    // A new attempt starts on the same route; the retained record is still
    // answerable until the next attempt publishes its own.
    app.step(kStart + 32ms, kReady);
    CHECK(json::parse(app.snapshot().state.player)["session"]["attempt"] == 4);
    removeSources(list);
}

TEST_CASE("Back restores source focus after playback") {
    namespace fs = std::filesystem;
    const auto list = sourcesWithOneMedia("focus");
    // A second source, so the row that must come back is not the first one.
    const fs::path second = fs::temp_directory_path() / "silo-app-focus-2.mkv";
    std::ofstream(second) << "x";
    auto shell = std::make_unique<ShellRuntime>(kStart, list.string());
    REQUIRE(shell->addSource(second.string()).outcome == platform::SourceOutcome::Applied);
    StubPlayer player;
    Application app(std::move(shell), player.binding());
    // Move off the first row, then play the second: focus travels with the
    // viewer, not with the route.
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Down, {}}).accepted);
    app.step(kStart, kReady);
    REQUIRE(app.snapshot().state.focusedElement == "source-1");
    openAttempt(app, player);
    // Back hides the chrome first, then leaves playback (the ordinary path).
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Back, {}}).accepted);
    app.step(kStart + 16ms, kReady);
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Back, {}}).accepted);
    app.step(kStart + 32ms, kReady);
    CHECK(player.stopCalls == 1);
    CHECK(app.snapshot().state.route == "sources");
    CHECK(app.snapshot().state.focusedElement == "source-1");
    CHECK(app.hud() == nullptr);
    std::error_code ec;
    fs::remove(second, ec);
    removeSources(list);
}

TEST_CASE("resume offer becomes a request only after it is chosen") {
    // The stored checkpoint names 41:12; the probe proved the same resource.
    constexpr std::int64_t kStoredNs = 41 * 60'000'000'000LL + 12'000'000'000LL;
    const auto list = sourcesWithOneMedia("resume");
    StubPlayer player;
    awaitStartDecision(player);
    player.resumeData.identity = "file:/media/film.mkv:1:2";
    player.resumeData.positionNs = kStoredNs;
    player.probeFacts.resourceIdentity = "file:/media/film.mkv:1:2";
    Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
    probeAttempt(app, player);
    // The offer is on screen and nothing has started.
    REQUIRE(app.resumePrompt() != nullptr);
    CHECK(app.resumePrompt()->focusedId() == ui::ResumePrompt::kResumeId);
    CHECK(player.startCalls == 0);
    CHECK(app.snapshot().state.route == "player");
    CHECK(app.snapshot().state.resume.identityKnown);
    CHECK(app.snapshot().state.resume.offeredPositionNs == kStoredNs);
    REQUIRE(app.snapshot().state.resume.decision.has_value());
    CHECK(*app.snapshot().state.resume.decision == "pending");
    // Time passing does not decide anything on the viewer's behalf.
    app.step(kStart + 32ms, kReady);
    app.step(kStart + 48ms, kReady);
    CHECK(player.startCalls == 0);
    REQUIRE(*app.snapshot().state.resume.decision == "pending");
    // Enter on the focused answer is the request: only now is the position
    // handed to the session, and it is the remembered one.
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Enter, {}}).accepted);
    app.step(kStart + 64ms, kReady);
    CHECK(player.startCalls == 1);
    CHECK(player.startPositionNs == kStoredNs);
    CHECK(*app.snapshot().state.resume.decision == "resume");
    CHECK(app.resumePrompt() == nullptr);
    CHECK(app.hud() != nullptr);
    removeSources(list);
}

TEST_CASE("start over begins at zero") {
    constexpr std::int64_t kStoredNs = 41 * 60'000'000'000LL;
    const auto list = sourcesWithOneMedia("start-over");
    StubPlayer player;
    awaitStartDecision(player);
    player.resumeData.identity = "file:/media/film.mkv:1:2";
    player.resumeData.positionNs = kStoredNs;
    player.probeFacts.resourceIdentity = player.resumeData.identity;
    Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
    probeAttempt(app, player);
    REQUIRE(app.resumePrompt() != nullptr);
    // Down to "Start over", Enter: the request is zero, not the checkpoint.
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Down, {}}).accepted);
    app.step(kStart + 32ms, kReady);
    REQUIRE(app.resumePrompt() != nullptr);
    CHECK(app.resumePrompt()->focusedId() == ui::ResumePrompt::kStartOverId);
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Enter, {}}).accepted);
    app.step(kStart + 48ms, kReady);
    CHECK(player.startCalls == 1);
    CHECK(player.startPositionNs == 0);
    CHECK(*app.snapshot().state.resume.decision == "startOver");
    removeSources(list);
}

TEST_CASE("chapter keys seek through the chapter list") {
    const auto list = sourcesWithOneMedia("chapters");
    StubPlayer player;
    awaitStartDecision(player);
    player.positionNs = 70'000'000'000LL; // inside the second chapter
    player.probeFacts.chapters = std::make_shared<const player::ChapterNavigation>(
        std::vector<player::Chapter>{{0, 0, "One"},
                                     {60'000'000'000LL, 120'000'000'000LL, "Two"},
                                     {120'000'000'000LL, 0, "Three"}},
        600'000'000'000LL);
    Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
    probeAttempt(app, player);
    // No checkpoint, so the attempt starts at zero without an offer.
    REQUIRE(app.hud() != nullptr);
    REQUIRE(app.snapshot().state.ui.chapter.has_value());
    CHECK(app.snapshot().state.ui.chapter->count == 3);
    CHECK(app.snapshot().state.ui.chapter->currentIndex == 1); // the observed position
    CHECK_FALSE(app.snapshot().state.ui.chapter->requestedIndex.has_value());
    // Right leaves the transport's play button for "Next >", Enter asks for it.
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Right, {}}).accepted);
    app.step(kStart + 16ms, kReady);
    CHECK(app.hud()->focusedId() == "player-hud-chapter-next");
    CHECK(app.hud()->visible());
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Enter, {}}).accepted);
    app.step(kStart + 32ms, kReady);
    CHECK(player.seekChapterIndex == 2);
    CHECK(app.snapshot().state.ui.chapter->requestedIndex == 2);
    // Back to "< Prev" and Enter: the chapter before the observed position.
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Left, {}}).accepted);
    app.step(kStart + 48ms, kReady);
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Left, {}}).accepted);
    app.step(kStart + 64ms, kReady);
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Enter, {}}).accepted);
    app.step(kStart + 80ms, kReady);
    CHECK(player.seekChapterIndex == 1);
    CHECK(app.snapshot().state.ui.chapter->requestedIndex == 1);
    removeSources(list);
}

TEST_CASE("watched retirement removes the session from Continue Watching") {
    using media::LibraryStore;
    const std::string id = "file:/media/film.mkv:9:9";
    const std::string uri = "/media/film.mkv";
    LibraryStore store;
    store.recordProgress(id, "Film", uri, 41 * 60'000'000'000LL, 100 * 60'000'000'000LL, 1000);
    REQUIRE(store.recent(10).size() == 1);
    // A confirmed natural end retires the point; an unconfirmed one does not.
    // Verified progress at 95% of a known duration retires it too.
    CHECK_FALSE(platform::Application::shouldRetireProgress(41 * 60'000'000'000LL,
                                                            100 * 60'000'000'000LL, false));
    CHECK(platform::Application::shouldRetireProgress(96 * 60'000'000'000LL,
                                                      100 * 60'000'000'000LL, false));
    CHECK_FALSE(platform::Application::shouldRetireProgress(94 * 60'000'000'000LL,
                                                            100 * 60'000'000'000LL, false));
    // An unknown duration is retired only by that confirmed end.
    CHECK_FALSE(platform::Application::shouldRetireProgress(96 * 60'000'000'000LL, 0, false));
    CHECK(platform::Application::shouldRetireProgress(96 * 60'000'000'000LL, 0, true));
    store.recordCompletion(id, "Film", uri, 100 * 60'000'000'000LL, 2000);
    CHECK(store.recent(10).empty());
    CHECK_FALSE(store.checkpoint(id).has_value());
    // The application sees the same fact: a watched item is never offered.
    const auto list = sourcesWithOneMedia("watched");
    StubPlayer player;
    awaitStartDecision(player);
    player.resumeData.identity = id;
    player.resumeData.watched = true;
    player.resumeData.positionNs = 41 * 60'000'000'000LL;
    player.probeFacts.resourceIdentity = id;
    Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
    probeAttempt(app, player);
    CHECK(app.resumePrompt() == nullptr);
    CHECK(player.startCalls == 1);
    CHECK(player.startPositionNs == 0);
    CHECK(app.snapshot().state.resume.watched);
    CHECK_FALSE(app.snapshot().state.resume.offeredPositionNs.has_value());
    removeSources(list);
}

TEST_CASE("an unknown identity never resumes") {
    const auto list = sourcesWithOneMedia("no-identity");
    StubPlayer player;
    awaitStartDecision(player);
    // A signed URL: storage knows a position but no identity to key it to.
    player.resumeData.identity.clear();
    player.resumeData.positionNs = 41 * 60'000'000'000LL;
    Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
    probeAttempt(app, player);
    CHECK(app.resumePrompt() == nullptr);
    CHECK_FALSE(app.snapshot().state.resume.identityKnown);
    CHECK_FALSE(app.snapshot().state.resume.offeredPositionNs.has_value());
    CHECK_FALSE(app.snapshot().state.resume.decision.has_value());
    CHECK(player.startCalls == 1);
    CHECK(player.startPositionNs == 0);
    removeSources(list);
}

TEST_CASE("an empty probe identity never trusts a stored checkpoint") {
    const auto list = sourcesWithOneMedia("unproven-probe");
    StubPlayer player;
    awaitStartDecision(player);
    // Storage remembers a position for this source, but the attempt proved no
    // identity: an unproven resource is UNKNOWN, so the stored checkpoint is
    // neither read nor re-keyed through it.
    player.resumeData.identity = "file:/media/film.mkv:1:2";
    player.resumeData.positionNs = 41 * 60'000'000'000LL;
    player.probeFacts.resourceIdentity.clear();
    Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
    probeAttempt(app, player);
    CHECK(app.resumePrompt() == nullptr);
    CHECK_FALSE(app.snapshot().state.resume.identityKnown);
    CHECK_FALSE(app.snapshot().state.resume.offeredPositionNs.has_value());
    CHECK(player.startCalls == 1);
    CHECK(player.startPositionNs == 0);
    removeSources(list);
}

TEST_CASE("a different proved identity is not the stored resource") {
    const auto list = sourcesWithOneMedia("other-version");
    StubPlayer player;
    awaitStartDecision(player);
    // The file was replaced: same URI, different bytes. The stored position
    // belongs to another version and is never offered for this one.
    player.resumeData.identity = "file:/media/film.mkv:1:2";
    player.resumeData.positionNs = 41 * 60'000'000'000LL;
    player.probeFacts.resourceIdentity = "file:/media/film.mkv:48000:7";
    Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
    probeAttempt(app, player);
    CHECK(app.resumePrompt() == nullptr);
    CHECK_FALSE(app.snapshot().state.resume.identityKnown);
    CHECK(player.startCalls == 1);
    CHECK(player.startPositionNs == 0);
    removeSources(list);
}
