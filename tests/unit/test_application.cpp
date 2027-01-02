#include <doctest.h>

#include <unistd.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "media/library_store.hpp"
#include "media/redact.hpp"
#include "media/sources_model.hpp"
#include "media/state_directory.hpp"
#include "media/state_worker.hpp"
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

// Saved links, as a device keeps them: no local file is created, so an HTTP
// source is the case under test.
std::filesystem::path sourcesWithUrls(const std::string& name,
                                      const std::vector<std::string>& uris) {
    namespace fs = std::filesystem;
    const fs::path list = fs::temp_directory_path() / ("silo-app-" + name + ".json");
    media::SourcesModel model;
    std::string error;
    for (const std::string& uri : uris) REQUIRE_MESSAGE(model.add(uri, error), error);
    REQUIRE(model.save(list.string()).status == media::StoreStatus::Ok);
    return list;
}

// One registered, available source: the Sources screen must be able to open it.
std::filesystem::path sourcesWithOneMedia(const std::string& name) {
    namespace fs = std::filesystem;
    const fs::path media = fs::temp_directory_path() / ("silo-app-" + name + ".mkv");
    std::ofstream(media) << "x";
    const fs::path list = fs::temp_directory_path() / ("silo-app-" + name + ".json");
    media::SourcesModel model;
    std::string error;
    REQUIRE(model.add(media.string(), error));
    REQUIRE(model.save(list.string()).status == media::StoreStatus::Ok);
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
    bool playingObserved = true;
    std::string evidence = "{}";
    int evidenceFetches = 0;
    std::vector<std::string> calls;
    std::vector<std::string> openedUris;
    int opens = 0;
    int stopCalls = 0;
    // Typed hold/terminal facts the TV binding carries to the application.
    player::HoldReason holdReason = player::HoldReason::None;
    player::TerminalReason terminalReason = player::TerminalReason::None;
    std::string terminalErrorText;
    std::optional<std::int64_t> verifiedPosition;
    std::int64_t seekTarget = -1;
    // The probe's inventory and the durable facts of the source: both are
    // facts the controller may read, never decide for itself.
    platform::ProbeFacts probeFacts;
    platform::ResumeFacts resumeData;
    StubPlayer() {
        // The identities these tests script are strong ones (a local file's stat
        // identity); the uncertain offer has its own test below.
        probeFacts.identityStrength = media::IdentityStrength::Verified;
        resumeData.identityStrength = media::IdentityStrength::Verified;
    }
    int startCalls = 0;
    std::int64_t startPositionNs = -1;
    // The audio stream the start request carried (-1 = the planned route).
    int startAudioIndex = -2;
    // A start the session refuses once, keeping the decision point open: the
    // viewer's next choice is then admitted.
    std::string startRefusalReason;
    bool startRefused = false;
    bool awaitingStart = true;
    // Every start request as the session received it, so a test can prove no
    // second attempt or substituted track was started.
    std::vector<int> startedAudio;
    // The wording the teardown completion will publish, and whether the
    // teardown is still running after the stop was admitted.
    std::string stopStatus;
    bool teardownRunning = false;
    int seekChapterIndex = -1;
    // The observed position the HUD reports (chapter maths reads it).
    std::int64_t positionNs = 60'000'000'000LL;
    // The choosers' conversation with the session: what the viewer asked for and
    // what the session answered. `refusalReason` non-empty = the choice is
    // refused with it and the previous track keeps playing.
    player::AudioSelectionResult audioSelection;
    player::SelectionResult subtitleSelection;
    std::string refusalReason;
    std::vector<int> audioPicks;
    std::vector<int> subtitlePicks;
    int subtitlesOffPicks = 0;
    // An admitted subtitle request the session has not proved applied.
    bool admitUnprovenSubtitle = false;
    // P0-9 subtitle controls/capability as the session publishes them.
    player::SubtitleControls subtitleControls;
    bool subtitleStyleSupported = false;
    std::string subtitleStyleReason = "No subtitle track selected";
    bool refuseSubtitleControls = false;
    int subtitleControlApplies = 0;

    PlayerBinding binding() {
        PlayerBinding b;
        b.open = [this](const std::string& uri, const std::string&, std::string& error) {
            ++opens;
            openedUris.push_back(uri);
            calls.push_back("open");
            terminalReason = player::TerminalReason::None;
            terminalErrorText.clear();
            verifiedPosition.reset();
            if (openState == PlayerBinding::OpenState::Failed) {
                error = "probe refused";
                active = false;
                return openState;
            }
            active = true;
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
        b.start = [this](std::int64_t startNs, int audioIndex, std::string& error) {
            calls.push_back("start");
            ++startCalls;
            startPositionNs = startNs;
            startAudioIndex = audioIndex;
            if (!startRefusalReason.empty() && !startRefused) {
                startRefused = true;
                error = startRefusalReason;
                return false;
            }
            startedAudio.push_back(audioIndex);
            return true;
        };
        b.awaitingStart = [this] { return awaitingStart; };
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
        b.stop = [this](const std::string& status, std::string&) {
            calls.push_back("stop");
            ++stopCalls;
            active = false;
            stopStatus = status;
            return true;
        };
        // The attempt's teardown is still running on its own thread: the
        // controller shows it and never waits for it.
        b.stopping = [this] { return teardownRunning; };
        b.seekTo = [this](std::int64_t targetNs, std::string&) {
            calls.push_back("seek");
            seekTarget = targetNs;
            return true;
        };
        b.active = [this] { return active; };
        b.playingObserved = [this] { return playingObserved; };
        b.hudModel = [this] {
            ui::PlayerHudModel model;
            model.title = "Fixture";
            model.paused = paused;
            model.buffering = holdReason != player::HoldReason::None;
            model.positionNs = positionNs;
            model.durationNs = 600'000'000'000LL;
            return model;
        };
        b.holdReason = [this] { return holdReason; };
        b.terminalReason = [this] { return terminalReason; };
        b.terminalError = [this] { return terminalErrorText; };
        b.verifiedPosition = [this] { return verifiedPosition; };
        b.evidence = [this] {
            ++evidenceFetches;
            return evidence;
        };
        b.audioSelection = [this] { return audioSelection; };
        b.subtitleSelection = [this] { return subtitleSelection; };
        b.selectAudio = [this](int streamIndex, std::string& error) {
            calls.push_back("selectAudio");
            audioPicks.push_back(streamIndex);
            audioSelection.requestedIndex = streamIndex;
            if (!refusalReason.empty()) {
                error = refusalReason;
                audioSelection.state = player::AudioSelectionState::Refused;
                audioSelection.reason = refusalReason;
                return false;
            }
            audioSelection.state = player::AudioSelectionState::Applied;
            audioSelection.activeIndex = streamIndex;
            audioSelection.reason.clear();
            ++audioSelection.revision;
            return true;
        };
        b.selectSubtitle = [this](int streamIndex, std::string& error) {
            calls.push_back("selectSubtitle");
            subtitlePicks.push_back(streamIndex);
            if (!refusalReason.empty()) {
                error = refusalReason;
                return false;
            }
            subtitleSelection.requested = streamIndex;
            subtitleSelection.revision += 1;
            if (admitUnprovenSubtitle) {
                subtitleSelection.appliedKnown = false;
                return true;
            }
            subtitleSelection.applied = streamIndex;
            subtitleSelection.appliedKnown = true;
            return true;
        };
        b.disableSubtitles = [this](std::string&) {
            calls.push_back("subtitlesOff");
            ++subtitlesOffPicks;
            subtitleSelection.requested = -1;
            subtitleSelection.applied = -1;
            subtitleSelection.appliedKnown = true;
            subtitleSelection.revision += 1;
            return true;
        };
        b.subtitleControls = [this] { return subtitleControls; };
        b.subtitleStyleSupported = [this] { return subtitleStyleSupported; };
        b.subtitleStyleReason = [this] { return subtitleStyleReason; };
        b.applySubtitleControls = [this](const player::SubtitleControls& controls,
                                         std::string& error) {
            calls.push_back("subtitleControls");
            if (refuseSubtitleControls) {
                error = "active renderer cannot honour that override";
                return false;
            }
            subtitleControls = controls;
            subtitleControls.normalize();
            ++subtitleControlApplies;
            return true;
        };
        return b;
    }
};

const debugapi::Element* firstVersionRow(const platform::AppSnapshot& snapshot) {
    for (const debugapi::Element& e : snapshot.state.elements)
        if (e.id.rfind("version-row-", 0) == 0) return &e;
    return nullptr;
}

const ui::Element* firstVersionRow(const ShellRuntime& rt) {
    const ui::Element* found = nullptr;
    ui::visitPreorder(rt.root(), [&](const ui::Element& e, const ui::Element*) {
        if (!found && e.id.rfind("version-row-", 0) == 0) found = &e;
    });
    return found;
}

const std::string* elementText(const platform::AppSnapshot& snapshot, const std::string& id) {
    for (const debugapi::Element& e : snapshot.state.elements)
        if (e.id == id) return &e.text;
    return nullptr;
}

// One stream of the probe inventory, as the demuxer published it.
player::StreamInfo stream(int index, player::StreamKind kind, std::string codec,
                          std::string language = {}, int channels = 0) {
    player::StreamInfo s;
    s.index = index;
    s.kind = kind;
    s.codecName = std::move(codec);
    s.language = std::move(language);
    s.channels = channels;
    s.sampleRate = kind == player::StreamKind::Audio ? 48000 : 0;
    return s;
}

// The failure a real remux produced: the preferred FLAC programme track has no
// Starfish route, and the only other track is an AAC alternate.
std::vector<player::StreamInfo> flacPlusAlternateStreams() {
    player::StreamInfo flac = stream(1, player::StreamKind::Audio, "flac", "eng", 6);
    flac.defaultTrack = true;
    return {flac, stream(2, player::StreamKind::Audio, "aac", "fra", 2)};
}

// A file that carries two audio tracks (6 and 2 channels, no layout name in the
// container) and one ASS subtitle track.
std::vector<player::StreamInfo> trackedStreams() {
    return {stream(1, player::StreamKind::Audio, "aac", "eng", 6),
            stream(2, player::StreamKind::Audio, "ac3", "fra", 2),
            stream(3, player::StreamKind::Subtitle, "ass", "eng")};
}

// The production shape of the open: the probe publishes its inventory and
// waits for the start decision instead of playing immediately.
void awaitStartDecision(StubPlayer& player) {
    player.openState = PlayerBinding::OpenState::Probing;
    player.pollState = PlayerBinding::OpenState::AwaitingStartDecision;
}

// Home is the landing route: the source list is the Sources tab in the root
// top bar. A test that opens a source first walks this exact path, then steps
// Down from the bar into the list content.
void openSources(Application& app) {
    if (app.snapshot().state.route == "sources") {
        if (app.snapshot().state.focusedElement.rfind("topbar-", 0) == 0) {
            REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Down, {}}).accepted);
            app.step(kStart, kReady);
        }
        return;
    }
    REQUIRE(app.snapshot().state.route == "home");
    for (int i = 0; i < 8 && app.snapshot().state.focusedElement.rfind("topbar-", 0) != 0; ++i) {
        REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Up, {}}).accepted);
        app.step(kStart, kReady);
    }
    const char* order[] = {"topbar-search", "topbar-home", "topbar-sources", "topbar-ether"};
    for (int i = 0; i < 8 && app.snapshot().state.focusedElement != "topbar-sources"; ++i) {
        int current = 0, target = 2;
        for (int j = 0; j < 4; ++j) {
            if (app.snapshot().state.focusedElement == order[j]) current = j;
        }
        REQUIRE(app.submit({AppCommand::Kind::Key,
                            current < target ? ui::RemoteKey::Right : ui::RemoteKey::Left,
                            {}})
                    .accepted);
        app.step(kStart, kReady);
    }
    REQUIRE(app.snapshot().state.focusedElement == "topbar-sources");
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Enter, {}}).accepted);
    app.step(kStart, kReady);
    REQUIRE(app.snapshot().state.route == "sources");
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Down, {}}).accepted);
    app.step(kStart, kReady);
}

// Opens the selected source and drives it to the start decision.
void probeAttempt(Application& app, StubPlayer& player) {
    openSources(app);
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Enter, {}}).accepted);
    app.step(kStart, kReady);              // open() admits the probe
    app.step(kStart + 16ms, kReady);       // poll() reports the inventory
    REQUIRE_FALSE(app.snapshot().state.route.empty());
}

// Opens the selected source and asserts the attempt owns the plane.
void openAttempt(Application& app, StubPlayer& player) {
    openSources(app);
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Enter, {}}).accepted);
    app.step(kStart, kReady);
    REQUIRE(player.opens == 1);
    REQUIRE(app.hud() != nullptr);
    REQUIRE(app.snapshot().playerOwnsSurface);
    CHECK(app.snapshot().state.route == "player");
}

struct TempStateDir {
    std::filesystem::path path;
    explicit TempStateDir(const std::string& name) {
        static int counter = 0;
        path = std::filesystem::temp_directory_path() /
               ("silo-app-pref-" + name + "-" + std::to_string(::getpid()) + "-" +
                std::to_string(++counter));
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
        std::filesystem::create_directories(path, ec);
    }
    ~TempStateDir() {
        std::error_code ec;
        std::filesystem::permissions(path, std::filesystem::perms::owner_all,
                                     std::filesystem::perm_options::replace, ec);
        std::filesystem::remove_all(path, ec);
    }
};

std::optional<media::StateResult> waitStateResult(media::StateWorker& worker) {
    for (int attempt = 0; attempt < 5000; ++attempt) {
        if (auto result = worker.poll()) return result;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return std::nullopt;
}

std::string sourceIdForList(const std::filesystem::path& list) {
    std::filesystem::path media = list;
    media.replace_extension(".mkv");
    return media::sourceIdFor(media.string());
}

json playerJson(const Application& app) { return json::parse(app.snapshot().state.player); }

media::TrackPreference audioPreference(const std::string& sourceId, const std::string& mediaId,
                                       std::string language, std::string codec,
                                       std::string stableTrackId = {},
                                       std::string channelLayout = {}) {
    media::TrackPreference preference;
    preference.mediaId = mediaId;
    preference.sourceId = sourceId;
    preference.identityStrength = media::IdentityStrength::Verified;
    preference.kind = media::TrackKind::Audio;
    preference.language = std::move(language);
    preference.codec = std::move(codec);
    preference.stableTrackId = std::move(stableTrackId);
    preference.channelLayout = std::move(channelLayout);
    preference.selectionRevision = 1;
    return preference;
}

media::TrackPreference subtitleOffPreference(const std::string& sourceId,
                                             const std::string& mediaId) {
    media::TrackPreference preference;
    preference.mediaId = mediaId;
    preference.sourceId = sourceId;
    preference.identityStrength = media::IdentityStrength::Verified;
    preference.kind = media::TrackKind::Subtitle;
    preference.explicitOff = true;
    preference.selectionRevision = 1;
    return preference;
}

} // namespace

TEST_CASE("physical and debug keys share one command order") {
    const auto list = sourcesWithOneMedia("order");
    StubPlayer player;
    Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
    openAttempt(app, player);
    // The physical remote enters the FIFO at id 6, the debug API at id 7: one
    // sequence, one application order, one pollable id per key.
    REQUIRE(app.enqueue(ui::RemoteKey::Enter)); // physical: pause
    const platform::CommandAck debug = app.submit({AppCommand::Kind::Key, ui::RemoteKey::Enter, {}});
    REQUIRE(debug.accepted); // debug: resume
    CHECK(debug.id == 7); // four navigation keys, the open, then these two
    // Admitted, not executed: both are pending until the frame thread runs.
    CHECK(app.completion(6).state == ShellRuntime::CommandResult::State::Pending);
    CHECK(app.completion(7).state == ShellRuntime::CommandResult::State::Pending);
    app.step(kStart, kReady);
    CHECK(app.completion(6).state == ShellRuntime::CommandResult::State::Applied);
    CHECK(app.completion(7).state == ShellRuntime::CommandResult::State::Applied);
    // Application order is admission order: open (and the shared P7 probe
    // check on an already-opened attempt), then Enter -> pause, Enter -> resume.
    REQUIRE(player.calls.size() == 4);
    CHECK(player.calls[0] == "open");
    CHECK(player.calls[1] == "probe");
    CHECK(player.calls[2] == "pause");
    CHECK(player.calls[3] == "resume");
    removeSources(list);
}

TEST_CASE("Back cancels an open awaiting the exported window") {
    const auto list = sourcesWithOneMedia("await");
    StubPlayer player;
    Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
    openSources(app);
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
    // The probe is still running: it owns the plane, nothing is playing yet,
    // and its chrome is visibly up. One physical Back dismisses that layer.
    CHECK(player.calls.back() == "open");
    REQUIRE(app.enqueue(ui::RemoteKey::Back));
    app.step(kStart + 16ms, kReady);
    REQUIRE(app.hud() != nullptr);
    CHECK_FALSE(app.hud()->visible());
    CHECK(player.stopCalls == 0);
    CHECK(app.snapshot().state.route == "player");
    // The next Back, with no visible layer left, abandons probing.
    REQUIRE(app.enqueue(ui::RemoteKey::Back));
    app.step(kStart + 32ms, kReady);
    CHECK(player.stopCalls == 1);
    CHECK(app.hud() == nullptr);
    CHECK(app.snapshot().state.route == "sources");
    // The abandoned probe answers anyway (late Opened): it cannot revive the
    // attempt and it cannot open a second one.
    player.pollState = PlayerBinding::OpenState::Opened;
    player.active = true;
    app.step(kStart + 48ms, kReady);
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
    // Up past the skip-back control reaches the timeline. Direction only
    // updates the visible scrub preview; OK commits exactly one seek.
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Up, {}}).accepted);
    app.step(kStart, kReady);
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Up, {}}).accepted);
    app.step(kStart, kReady);
    REQUIRE(app.hud()->focusedId() == "player-hud-track");
    CHECK(player.seekTarget == -1);
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Right, {}}).accepted);
    app.step(kStart, kReady);
    CHECK(player.seekTarget == -1); // preview only, no speculative seek
    CHECK(app.hud()->scrubbing());
    CHECK(app.hud()->scrubPreviewNs() == 70'000'000'000LL);
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Enter, {}}).accepted);
    app.step(kStart, kReady);
    CHECK(player.calls.back() == "seek");
    CHECK(player.seekTarget == 70'000'000'000LL); // observed position + 10s step
    CHECK_FALSE(app.hud()->scrubbing());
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
    // No store is bound, so the add applies in memory only and says so; this
    // test is about focus, not durability.
    std::string addError;
    REQUIRE(shell->submit(ShellRuntime::CommandOp::AddSource, ui::RemoteKey::Enter,
                          second.string(), addError) != 0);
    shell->step(kStart);
    REQUIRE(shell->snapshot(0, 0).sources.count == 2);
    StubPlayer player;
    Application app(std::move(shell), player.binding());
    // Move off the first row, then play the second: focus travels with the
    // viewer, not with the route.
    openSources(app);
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
    CHECK(app.snapshot().state.resume.identityStrength == "verified");
    CHECK(app.snapshot().state.resume.offeredPositionNs == kStoredNs);
    REQUIRE(app.snapshot().state.resume.decision.has_value());
    CHECK(*app.snapshot().state.resume.decision == "pending");
    // A verified offer does not warn about the link.
    REQUIRE(app.resumePrompt() != nullptr);
    const ui::Element* resumeText =
        ui::findElement(app.resumePrompt()->root(), ui::ResumePrompt::kResumeId);
    REQUIRE(resumeText != nullptr);
    CHECK(resumeText->text == "Resume from 41:12");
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

TEST_CASE("ResumeExact tolerates a newer durable checkpoint on the same verified edition") {
    constexpr std::int64_t kStaleDetailNs = 20 * 60'000'000'000LL;
    constexpr std::int64_t kFreshStoredNs = 20 * 60'000'000'000LL + 5'000'000'000LL;
    const auto list = sourcesWithOneMedia("resume-exact-tick");
    std::filesystem::path media = list;
    media.replace_extension(".mkv");
    const std::string srcId = media::sourceIdFor(media.string());
    auto library = std::make_shared<media::LibraryStore>();
    library->recordProgress("file:/media/film.mkv:1:2", "Film", media.string(),
                            media::IdentityStrength::Verified, kStaleDetailNs,
                            100LL * 60 * 1'000'000'000, 5000, srcId);
    StubPlayer player;
    awaitStartDecision(player);
    player.resumeData.identity = "file:/media/film.mkv:1:2";
    player.resumeData.positionNs = kFreshStoredNs;
    player.probeFacts.resourceIdentity = "file:/media/film.mkv:1:2";
    Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
    app.setLibrary(library);
    REQUIRE(app.snapshot().state.focusedElement == "home-cw-0");
    // Open Detail (captures kStaleDetailNs on detail-play).
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Enter, {}}).accepted);
    app.step(kStart + 16ms, kReady);
    REQUIRE(app.snapshot().state.route == "detail");
    REQUIRE(app.snapshot().state.focusedElement == "detail-play");
    // Press ResumeExact while durable resumeData already advanced to kFreshStoredNs.
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Enter, {}}).accepted);
    app.step(kStart + 32ms, kReady); // open() admits the probe
    app.step(kStart + 48ms, kReady); // poll() runs decideStart()
    CHECK(player.startCalls == 1);
    CHECK(player.startPositionNs == kFreshStoredNs);
    REQUIRE(app.snapshot().state.resume.decision.has_value());
    CHECK(*app.snapshot().state.resume.decision == "resume");
    CHECK(app.recoverySheet() == nullptr);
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
    // Right walks the transport row (skip-forward, Prev, Next), Enter asks
    // for the focused "Next ch".
    for (int i = 0; i < 6 && app.hud()->focusedId() != "player-hud-chapter-next"; ++i) {
        REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Right, {}}).accepted);
        app.step(kStart + 16ms, kReady);
    }
    REQUIRE(app.hud()->focusedId() == "player-hud-chapter-next");
    CHECK(app.hud()->visible());
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Enter, {}}).accepted);
    app.step(kStart + 32ms, kReady);
    CHECK(player.seekChapterIndex == 2);
    CHECK(app.snapshot().state.ui.chapter->requestedIndex == 2);
    // Left to "< Prev" and Enter: the chapter before the observed position.
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Left, {}}).accepted);
    app.step(kStart + 48ms, kReady);
    REQUIRE(app.hud()->focusedId() == "player-hud-chapter-prev");
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Enter, {}}).accepted);
    app.step(kStart + 64ms, kReady);
    CHECK(player.seekChapterIndex == 1);
    CHECK(app.snapshot().state.ui.chapter->requestedIndex == 1);
    removeSources(list);
}

TEST_CASE("watched retirement removes the session from Continue Watching") {
    using media::LibraryStore;
    const std::string id = "file:/media/film.mkv:9:9";
    const std::string uri = "/media/film.mkv";
    LibraryStore store;
    store.recordProgress(id, "Film", uri, media::IdentityStrength::Verified,
                        41 * 60'000'000'000LL, 100 * 60'000'000'000LL, 1000);
    REQUIRE(store.recent(10).size() == 1);
    // A confirmed natural end retires the point; an unconfirmed one does not.
    // Verified progress at 90% of a known duration retires it too.
    CHECK_FALSE(platform::Application::shouldRetireProgress(41 * 60'000'000'000LL,
                                                            100 * 60'000'000'000LL, false));
    CHECK(platform::Application::shouldRetireProgress(90 * 60'000'000'000LL,
                                                      100 * 60'000'000'000LL, false));
    CHECK_FALSE(platform::Application::shouldRetireProgress(89 * 60'000'000'000LL,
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

TEST_CASE("ending or credits chapter defines the effective end instead of 90% guesswork") {
    constexpr std::int64_t kSec = 1'000'000'000LL;
    constexpr std::int64_t kDur = 24 * 60 * kSec; // 24m anime episode
    const player::ChapterNavigation animeChapters(
        {
            {0, 90 * kSec, "Prologue"},
            {90 * kSec, 180 * kSec, "Opening Credits"},
            {180 * kSec, 720 * kSec, "Part A"},
            {720 * kSec, 1230 * kSec, "Part B"},
            {1230 * kSec, 1320 * kSec, "ED"},          // 20:30 = 85.4% (< 90%)
            {1320 * kSec, kDur, "Next Episode"},       // 22:00
        },
        kDur);
    const auto effectiveEnd =
        platform::Application::effectiveEndPositionNs(&animeChapters, kDur);
    REQUIRE(effectiveEnd.has_value());
    CHECK(*effectiveEnd == 1230 * kSec);
    // Reaching the Ending/ED chapter retires progress even though 85.4% < 90%.
    CHECK_FALSE(platform::Application::shouldRetireProgress(1229 * kSec, kDur, false, effectiveEnd));
    CHECK(platform::Application::shouldRetireProgress(1230 * kSec, kDur, false, effectiveEnd));

    // False-positive checks: words containing "ed" or early "Opening Credits" must not match.
    CHECK_FALSE(platform::Application::isCreditsChapter("Opening Credits"));
    CHECK_FALSE(platform::Application::isCreditsChapter("Redacted"));
    CHECK_FALSE(platform::Application::isCreditsChapter("The Wedding"));
    CHECK(platform::Application::isCreditsChapter("ED"));
    CHECK(platform::Application::isCreditsChapter("ED2"));
    CHECK(platform::Application::isCreditsChapter("End Credits"));
    CHECK(platform::Application::isCreditsChapter("Ending"));
    CHECK(platform::Application::isCreditsChapter("Staff Roll"));

    // Without an ending/credits chapter, fall back to the 90% threshold.
    const player::ChapterNavigation plainChapters(
        {{0, 600 * kSec, "Chapter 1"},
         {600 * kSec, 1200 * kSec, "Chapter 2"},
         {1200 * kSec, kDur, "Chapter 3"}},
        kDur);
    const auto noEnd = platform::Application::effectiveEndPositionNs(&plainChapters, kDur);
    CHECK_FALSE(noEnd.has_value());
    CHECK_FALSE(platform::Application::shouldRetireProgress(1295 * kSec, kDur, false, noEnd));
    CHECK(platform::Application::shouldRetireProgress(1296 * kSec, kDur, false, noEnd));
}

TEST_CASE("skip intro and recap chapter detection obeys guardrails and seeks cleanly") {
    constexpr std::int64_t kSec = 1'000'000'000LL;
    constexpr std::int64_t kDur = 24 * 60 * kSec; // 24m episode
    const player::ChapterNavigation chapters(
        {
            {0, 45 * kSec, "Previously On"},       // Recap: 45 s
            {45 * kSec, 120 * kSec, "Prologue"},   // Normal scene
            {120 * kSec, 210 * kSec, "OP1"},       // Intro: 90 s
            {210 * kSec, 720 * kSec, "Episode 1"}, // Contains "op" inside "Episode" -> must NOT match
            {720 * kSec, 1230 * kSec, "Part B"},
            {1230 * kSec, 1320 * kSec, "Ending"},
        },
        kDur);

    // Inside Recap (0..43s)
    const auto recap = platform::Application::detectSkipSegment(&chapters, 10 * kSec, kDur);
    REQUIRE(recap.has_value());
    CHECK(recap->kind == platform::Application::SkipSegmentKind::Recap);
    CHECK(recap->chapterIndex == 0);
    CHECK(recap->targetChapterIndex == 1);
    CHECK(recap->endNs == 45 * kSec);
    // Hides 2 s before end
    CHECK_FALSE(platform::Application::detectSkipSegment(&chapters, 43 * kSec, kDur).has_value());

    // Prologue is not skippable
    CHECK_FALSE(platform::Application::detectSkipSegment(&chapters, 60 * kSec, kDur).has_value());

    // Inside OP1 (120..208s)
    const auto intro = platform::Application::detectSkipSegment(&chapters, 135 * kSec, kDur);
    REQUIRE(intro.has_value());
    CHECK(intro->kind == platform::Application::SkipSegmentKind::Intro);
    CHECK(intro->chapterIndex == 2);
    CHECK(intro->targetChapterIndex == 3);
    CHECK(intro->endNs == 210 * kSec);

    // "Episode 1" contains "op" inside a word — must NOT false-trigger!
    CHECK_FALSE(platform::Application::detectSkipSegment(&chapters, 250 * kSec, kDur).has_value());

    // Mis-tagged 10-minute "Opening" (> 4 min guardrail) must NOT trigger Skip Intro!
    const player::ChapterNavigation badChapters(
        {{0, 600 * kSec, "Opening"}, {600 * kSec, kDur, "Part 2"}}, kDur);
    CHECK_FALSE(platform::Application::detectSkipSegment(&badChapters, 30 * kSec, kDur).has_value());

    // Late "Opening" past 40% of duration must NOT trigger!
    const player::ChapterNavigation lateChapters(
        {{0, 700 * kSec, "Act 1"}, {700 * kSec, 790 * kSec, "Opening"}, {790 * kSec, kDur, "Act 2"}},
        kDur);
    CHECK_FALSE(platform::Application::detectSkipSegment(&lateChapters, 720 * kSec, kDur).has_value());
}

TEST_CASE("an uncertain identity offers an explicitly unverified resume") {
    // A link whose server sends no validator: the identity is a length-only
    // digest, recorded under the same weak strength.
    constexpr std::int64_t kStoredNs = 41 * 60'000'000'000LL + 12'000'000'000LL;
    const auto list = sourcesWithOneMedia("uncertain-resume");
    StubPlayer player;
    awaitStartDecision(player);
    player.probeFacts.resourceIdentity = "length-only-digest";
    player.probeFacts.identityStrength = media::IdentityStrength::Uncertain;
    player.resumeData.identity = "length-only-digest";
    player.resumeData.identityStrength = media::IdentityStrength::Uncertain;
    player.resumeData.positionNs = kStoredNs;
    Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
    probeAttempt(app, player);
    // The offer exists, names the remembered position and says what it is worth.
    REQUIRE(app.resumePrompt() != nullptr);
    CHECK(app.resumePrompt()->focusedId() == ui::ResumePrompt::kResumeId);
    CHECK(player.startCalls == 0);
    CHECK(app.snapshot().state.resume.identityKnown);
    CHECK(app.snapshot().state.resume.identityStrength == "uncertain");
    CHECK(app.snapshot().state.resume.offeredPositionNs == kStoredNs);
    const ui::Element* resumeText =
        ui::findElement(app.resumePrompt()->root(), ui::ResumePrompt::kResumeId);
    REQUIRE(resumeText != nullptr);
    CHECK(resumeText->text ==
          "Resume from 41:12" + std::string(ui::ResumePrompt::kUnverifiedSuffix));
    CHECK(resumeText->text.find("not be verified") != std::string::npos);
    // The viewer's answer is still the only thing that starts playback.
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Enter, {}}).accepted);
    app.step(kStart + 32ms, kReady);
    CHECK(player.startCalls == 1);
    CHECK(player.startPositionNs == kStoredNs);
    removeSources(list);
}

TEST_CASE("an identity recorded as uncertain is not matched by a verified probe") {
    // The two are different claims about the same bytes, so they are never
    // collapsed into one: nothing plays from the stored position on a guess.
    constexpr std::int64_t kStoredNs = 41 * 60'000'000'000LL;
    const auto list = sourcesWithOneMedia("strength-mismatch");
    StubPlayer player;
    awaitStartDecision(player);
    player.probeFacts.resourceIdentity = "same-digest";
    player.probeFacts.identityStrength = media::IdentityStrength::Verified;
    player.resumeData.identity = "same-digest";
    player.resumeData.identityStrength = media::IdentityStrength::Uncertain;
    player.resumeData.positionNs = kStoredNs;
    Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
    probeAttempt(app, player);
    CHECK(app.resumePrompt() == nullptr);
    CHECK_FALSE(app.snapshot().state.resume.identityKnown);
    CHECK(app.snapshot().state.resume.identityStrength == "unknown");
    CHECK(player.startCalls == 1);
    CHECK(player.startPositionNs == 0);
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

// ---- the track choosers ----

namespace {

// The frame the choosers' rows are read from: the app already holds the probe.
void openChooser(Application& app, StubPlayer& player, const char* control) {
    (void)player;
    for (int i = 0; i < 8 && app.hud()->focusedId() != control; ++i) {
        REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Right, {}}).accepted);
        app.step(kStart + 16ms, kReady);
    }
    REQUIRE(app.hud()->focusedId() == control);
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Enter, {}}).accepted);
    app.step(kStart + 32ms, kReady);
}

bool startsWith(const std::string* text, std::string_view prefix) {
    return text != nullptr && text->rfind(prefix, 0) == 0;
}

} // namespace

TEST_CASE("the choosers list the probe's streams and invent no layout") {
    const auto list = sourcesWithOneMedia("choosers");
    StubPlayer player;
    awaitStartDecision(player);
    player.probeFacts.streams = trackedStreams();
    Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
    probeAttempt(app, player);
    REQUIRE(app.hud() != nullptr);
    // The file carries both kinds, so the transport row offers both.
    CHECK(elementText(app.snapshot(), "player-hud-audio") != nullptr);
    CHECK(elementText(app.snapshot(), "player-hud-subtitles") != nullptr);
    CHECK(app.snapshot().state.ui.hudMenu == "none");

    openChooser(app, player, "player-hud-audio");
    CHECK(app.snapshot().state.ui.hudMenu == "audio");
    // The rows are the probed streams: the language as stored, the codec the
    // probe read, and the channel count because the container carried no layout
    // name. Nothing claims "5.1" the file never declared.
    const std::string* first = elementText(app.snapshot(), "track-row-0");
    REQUIRE(first != nullptr);
    CHECK(*first == "eng - AAC 6 channels");
    const std::string* second = elementText(app.snapshot(), "track-row-1");
    REQUIRE(second != nullptr);
    CHECK(*second == "fra - AC3 2 channels");
    CHECK(elementText(app.snapshot(), "track-row-2") == nullptr);

    // Back closes the menu without leaving the chrome or choosing anything.
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Back, {}}).accepted);
    app.step(kStart + 48ms, kReady);
    CHECK(app.snapshot().state.ui.hudMenu == "none");
    CHECK(player.audioPicks.empty());
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Right, {}}).accepted);
    app.step(kStart + 64ms, kReady);
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Enter, {}}).accepted);
    app.step(kStart + 80ms, kReady);
    CHECK(app.snapshot().state.ui.hudMenu == "subtitles");
    // Off first (and marked active: no subtitle stream is selected), then the
    // streams the probe published. The settings entry has no stream behind it
    // and so is not a row of the inventory.
    const std::string* off = elementText(app.snapshot(), "track-row-0");
    REQUIRE(off != nullptr);
    CHECK(*off == "* " + std::string(ui::TrackMenu::kOffLabel));
    const std::string* ass = elementText(app.snapshot(), "track-row-1");
    REQUIRE(ass != nullptr);
    CHECK(*ass == "eng - ass");
    removeSources(list);
}

TEST_CASE("choosing a track reaches the session and is reported back") {
    const auto list = sourcesWithOneMedia("track-choice");
    StubPlayer player;
    awaitStartDecision(player);
    player.probeFacts.streams = trackedStreams();
    Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
    probeAttempt(app, player);
    REQUIRE(app.hud() != nullptr);
    openChooser(app, player, "player-hud-audio");
    // Down to the second audio stream and Enter: the session is asked for it.
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Down, {}}).accepted);
    app.step(kStart + 48ms, kReady);
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Enter, {}}).accepted);
    app.step(kStart + 64ms, kReady);
    CHECK(player.audioPicks == std::vector<int>{2});
    CHECK(app.snapshot().state.ui.hudMenu == "none");
    // The session applied it, so the HUD's marks move to the track that plays.
    app.step(kStart + 80ms, kReady);
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Enter, {}}).accepted);
    app.step(kStart + 96ms, kReady);
    REQUIRE(app.snapshot().state.ui.hudMenu == "audio");
    CHECK(startsWith(elementText(app.snapshot(), "track-row-0"), "eng - AAC 6 channels"));
    CHECK(startsWith(elementText(app.snapshot(), "track-row-1"), "* fra - AC3 2 channels"));
    removeSources(list);
}

TEST_CASE("a refused choice keeps the previous track and names the reason") {
    const auto list = sourcesWithOneMedia("track-refused");
    StubPlayer player;
    awaitStartDecision(player);
    player.probeFacts.streams = trackedStreams();
    player.audioSelection.activeIndex = 1; // the track that is decoding
    player.refusalReason = "audio track 2 is not the routed one";
    Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
    probeAttempt(app, player);
    REQUIRE(app.hud() != nullptr);
    openChooser(app, player, "player-hud-audio");
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Down, {}}).accepted);
    app.step(kStart + 48ms, kReady);
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Enter, {}}).accepted);
    app.step(kStart + 64ms, kReady);
    CHECK(player.audioPicks == std::vector<int>{2});
    // The viewer is told why, and the session never replaced the working track.
    CHECK(app.sourceStatus() == "Audio refused: audio track 2 is not the routed one");
    CHECK(player.audioSelection.activeIndex == 1);
    app.step(kStart + 80ms, kReady);
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Enter, {}}).accepted);
    app.step(kStart + 96ms, kReady);
    REQUIRE(app.snapshot().state.ui.hudMenu == "audio");
    CHECK(startsWith(elementText(app.snapshot(), "track-row-0"), "* eng - AAC 6 channels"));
    CHECK_FALSE(startsWith(elementText(app.snapshot(), "track-row-1"), "* "));
    removeSources(list);
}

TEST_CASE("a switch refused after admission is named once") {
    const auto list = sourcesWithOneMedia("track-async-refused");
    StubPlayer player;
    awaitStartDecision(player);
    player.probeFacts.streams = trackedStreams();
    player.audioSelection.activeIndex = 1;
    Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
    probeAttempt(app, player);
    REQUIRE(app.hud() != nullptr);
    openChooser(app, player, "player-hud-audio");
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Down, {}}).accepted);
    app.step(kStart + 48ms, kReady);
    // Admitted: the switch is pending, not applied, so nothing is claimed yet.
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Enter, {}}).accepted);
    app.step(kStart + 64ms, kReady);
    CHECK(player.audioPicks == std::vector<int>{2});
    CHECK_FALSE(startsWith(&app.sourceStatus(), "Audio refused"));
    // The transaction could not prove the target: the previous track plays on
    // and the reason is the session's own.
    player.audioSelection.state = player::AudioSelectionState::Refused;
    player.audioSelection.reason = "no accepted target audio near the reprime point";
    player.audioSelection.revision = 4;
    app.step(kStart + 80ms, kReady);
    CHECK(app.sourceStatus() ==
          "Audio refused: no accepted target audio near the reprime point");
    player.audioSelection.reason = "a second reason"; // the same refusal, not a new one
    app.step(kStart + 96ms, kReady);
    CHECK(app.sourceStatus() ==
          "Audio refused: no accepted target audio near the reprime point");
    removeSources(list);
}

TEST_CASE("subtitles off clears the selection") {
    const auto list = sourcesWithOneMedia("subtitles-off");
    StubPlayer player;
    awaitStartDecision(player);
    player.probeFacts.streams = trackedStreams();
    player.subtitleSelection = player::SelectionResult{3, 3, 1, true, {}};
    Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
    probeAttempt(app, player);
    REQUIRE(app.hud() != nullptr);
    // Right past skip-forward and the audio control onto Subtitles, then
    // Enter: the subtitle menu offers Off first and the file's own streams.
    for (int i = 0; i < 6 && app.hud()->focusedId() != "player-hud-subtitles"; ++i) {
        REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Right, {}}).accepted);
        app.step(kStart + 16ms, kReady);
    }
    REQUIRE(app.hud()->focusedId() == "player-hud-subtitles");
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Enter, {}}).accepted);
    app.step(kStart + 48ms, kReady);
    REQUIRE(app.snapshot().state.ui.hudMenu == "subtitles");
    CHECK(startsWith(elementText(app.snapshot(), "track-row-1"), "* eng - ass"));
    // Up to Off and Enter: the session is told to turn subtitles off, and the
    // marks follow the cleared selection.
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Up, {}}).accepted);
    app.step(kStart + 64ms, kReady);
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Enter, {}}).accepted);
    app.step(kStart + 80ms, kReady);
    CHECK(player.subtitlesOffPicks == 1);
    CHECK(player.subtitlePicks.empty());
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Enter, {}}).accepted);
    app.step(kStart + 96ms, kReady);
    REQUIRE(app.snapshot().state.ui.hudMenu == "subtitles");
    const std::string* off = elementText(app.snapshot(), "track-row-0");
    REQUIRE(off != nullptr);
    CHECK(*off == "* " + std::string(ui::TrackMenu::kOffLabel));
    CHECK_FALSE(startsWith(elementText(app.snapshot(), "track-row-1"), "* "));
    removeSources(list);
}

// ---- the start decision: audio choice ----

TEST_CASE("an audio choice is offered instead of a cancelled open") {
    const auto list = sourcesWithOneMedia("audio-choice-offer");
    StubPlayer player;
    awaitStartDecision(player);
    player.probeFacts.streams = flacPlusAlternateStreams();
    player.probeFacts.audioChoiceRequired = true;
    Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
    probeAttempt(app, player);
    // The probe said a supported alternate exists: the chooser is the decision,
    // not a cancelled open.
    REQUIRE(app.hud() != nullptr);
    CHECK(app.snapshot().state.ui.hudMenu == "audio");
    CHECK(app.hud()->trackMenu() != nullptr);
    CHECK(player.startCalls == 0);
    CHECK_FALSE(startsWith(&app.sourceStatus(), "Cannot play"));
    // Every track the file carries is listed; the one this TV cannot decode is
    // marked refused with the route's own reason, and the container's default
    // flag is visible.
    const std::string* refused = elementText(app.snapshot(), "track-row-0");
    REQUIRE(refused != nullptr);
    CHECK(*refused ==
          "eng (default) - flac 6 channels - no Starfish codec for audio codec: flac");
    const std::string* alternate = elementText(app.snapshot(), "track-row-1");
    REQUIRE(alternate != nullptr);
    CHECK(*alternate == "fra - AAC 2 channels");
    // The choosable alternate is focused; choosing it starts THIS open on that
    // stream, at zero because no resume was offered.
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Enter, {}}).accepted);
    app.step(kStart + 32ms, kReady);
    CHECK(player.startCalls == 1);
    CHECK(player.startPositionNs == 0);
    CHECK(player.startAudioIndex == 2);
    CHECK(player.startedAudio == std::vector<int>{2});
    CHECK(player.opens == 1); // no second probe, no reopen
    CHECK(app.hud() != nullptr);
    CHECK(app.snapshot().state.ui.hudMenu == "none");
    removeSources(list);
}

TEST_CASE("the chosen audio continues the same open at the chosen position") {
    constexpr std::int64_t kStoredNs = 41 * 60'000'000'000LL + 12'000'000'000LL;
    const auto list = sourcesWithOneMedia("audio-choice-resume");
    StubPlayer player;
    awaitStartDecision(player);
    player.resumeData.identity = "file:/media/film.mkv:1:2";
    player.resumeData.positionNs = kStoredNs;
    player.probeFacts.resourceIdentity = player.resumeData.identity;
    player.probeFacts.streams = flacPlusAlternateStreams();
    player.probeFacts.audioChoiceRequired = true;
    Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
    probeAttempt(app, player);
    // Both answers are owed; the resume offer names the audio answer it still
    // awaits instead of hiding it.
    REQUIRE(app.resumePrompt() != nullptr);
    const std::string* audioRow = elementText(app.snapshot(), "resume-audio");
    REQUIRE(audioRow != nullptr);
    CHECK(*audioRow == "Choose audio track...");
    CHECK(player.startCalls == 0);
    // Resume first: the chooser is now the only owed answer.
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Enter, {}}).accepted);
    app.step(kStart + 32ms, kReady);
    CHECK(app.resumePrompt() == nullptr);
    CHECK(app.snapshot().state.ui.hudMenu == "audio");
    CHECK(player.startCalls == 0);
    // The chosen track continues the same open at the remembered position.
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Enter, {}}).accepted);
    app.step(kStart + 48ms, kReady);
    CHECK(player.startCalls == 1);
    CHECK(player.startPositionNs == kStoredNs);
    CHECK(player.startAudioIndex == 2);
    CHECK(player.startedAudio == std::vector<int>{2});
    CHECK(player.opens == 1);
    removeSources(list);
}

TEST_CASE("the audio choice can be answered before the resume offer") {
    constexpr std::int64_t kStoredNs = 41 * 60'000'000'000LL + 12'000'000'000LL;
    const auto list = sourcesWithOneMedia("audio-choice-first");
    StubPlayer player;
    awaitStartDecision(player);
    player.resumeData.identity = "file:/media/film.mkv:1:2";
    player.resumeData.positionNs = kStoredNs;
    player.probeFacts.resourceIdentity = player.resumeData.identity;
    player.probeFacts.streams = flacPlusAlternateStreams();
    player.probeFacts.audioChoiceRequired = true;
    Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
    probeAttempt(app, player);
    REQUIRE(app.resumePrompt() != nullptr);
    // Resume offer -> Start over -> Audio -> Cancel: the offer's own audio row.
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Down, {}}).accepted);
    app.step(kStart + 16ms, kReady);
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Down, {}}).accepted);
    app.step(kStart + 32ms, kReady);
    REQUIRE(app.resumePrompt()->focusedId() == ui::ResumePrompt::kAudioId);
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Enter, {}}).accepted);
    app.step(kStart + 48ms, kReady);
    // The audio answer is taken first; the resume answer was not lost.
    CHECK(app.resumePrompt() == nullptr);
    CHECK(app.snapshot().state.ui.hudMenu == "audio");
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Enter, {}}).accepted);
    app.step(kStart + 64ms, kReady);
    REQUIRE(app.resumePrompt() != nullptr);
    const std::string* audioRow = elementText(app.snapshot(), "resume-audio");
    REQUIRE(audioRow != nullptr);
    CHECK(*audioRow == "Audio: fra - AAC 2 channels");
    CHECK(player.startCalls == 0);
    // The resume answer completes the decision: one start, both answers.
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Enter, {}}).accepted);
    app.step(kStart + 80ms, kReady);
    CHECK(player.startCalls == 1);
    CHECK(player.startPositionNs == kStoredNs);
    CHECK(player.startAudioIndex == 2);
    CHECK(player.opens == 1);
    removeSources(list);
}

TEST_CASE("a refused last track never starts playback with another") {
    const auto list = sourcesWithOneMedia("audio-choice-refused");
    StubPlayer player;
    awaitStartDecision(player);
    player.probeFacts.streams = flacPlusAlternateStreams();
    player.probeFacts.audioChoiceRequired = true;
    player.startRefusalReason = "chosen audio track 2 has no route: no decoder resident";
    Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
    probeAttempt(app, player);
    REQUIRE(app.hud() != nullptr);
    // The only supported track is chosen and the session refuses it after
    // admission. Nothing else may start in its place.
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Enter, {}}).accepted);
    app.step(kStart + 32ms, kReady);
    CHECK(player.startCalls == 1);
    CHECK(player.startAudioIndex == 2);
    CHECK(player.startedAudio.empty());
    CHECK(app.sourceStatus() ==
          "Audio refused: chosen audio track 2 has no route: no decoder resident");
    CHECK(app.snapshot().state.ui.hudMenu == "audio"); // the chooser stays up
    CHECK(app.snapshot().state.route == "player");
    // The same track is still the only choice, and the next answer is admitted.
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Enter, {}}).accepted);
    app.step(kStart + 48ms, kReady);
    CHECK(player.startCalls == 2);
    CHECK(player.startedAudio == std::vector<int>{2});
    CHECK(player.startAudioIndex == 2);
    removeSources(list);
}

TEST_CASE("no supported audio track is named, not covered by a bare Cannot play") {
    std::vector<player::AudioCandidate> flacOnly(1);
    flacOnly[0].codec = "flac";
    flacOnly[0].supported = false;
    CHECK(platform::Application::audioRefusalText("unsupported audio track: flac",
                                                  flacOnly) ==
          "FLAC audio is not supported by this TV and no other track exists");
    // A supported alternate means the attempt's own reason is what to say.
    std::vector<player::AudioCandidate> withAlternate = flacOnly;
    withAlternate.push_back(player::AudioCandidate{});
    withAlternate.back().codec = "aac";
    withAlternate.back().supported = true;
    CHECK(platform::Application::audioRefusalText("playback failed", withAlternate) ==
          "playback failed");
    // A file with no audio at all keeps its own error.
    CHECK(platform::Application::audioRefusalText("multiple video tracks", {}) ==
          "multiple video tracks");
}

TEST_CASE("the state publishes the HUD's own elements during playback") {
    const auto list = sourcesWithOneMedia("hud-elements");
    StubPlayer player;
    Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
    openAttempt(app, player);
    // The player owns the surface: the list underneath is neither what the
    // viewer sees nor what a device script can address.
    CHECK(elementText(app.snapshot(), "player-hud-play") != nullptr);
    CHECK(elementText(app.snapshot(), "source-0") == nullptr);
    CHECK(elementText(app.snapshot(), "sources-status") == nullptr);
    CHECK(app.snapshot().state.ui.hudVisible);
    CHECK(app.snapshot().state.ui.hudMenu == "none");
    // Hidden chrome publishes nothing to reach; the transport is still the
    // player's.
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Back, {}}).accepted);
    app.step(kStart + 16ms, kReady);
    CHECK_FALSE(app.snapshot().state.ui.hudVisible);
    // Leaving playback publishes the list again, with the attempt's record.
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Back, {}}).accepted);
    app.step(kStart + 32ms, kReady);
    REQUIRE(app.hud() == nullptr);
    CHECK(elementText(app.snapshot(), "source-0") != nullptr);
    CHECK(elementText(app.snapshot(), "player-hud-play") == nullptr);
    CHECK(app.snapshot().state.ui.hudMenu == "none");
    removeSources(list);
}

TEST_CASE("back leaves playback while the teardown is still running") {
    const auto list = sourcesWithOneMedia("stopping");
    StubPlayer player;
    Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
    openAttempt(app, player);
    // The attempt's teardown is outstanding: Back must return the viewer to the
    // list and say so, not hold the frame loop until the media close finishes.
    player.teardownRunning = true;
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Back, {}}).accepted);
    app.step(kStart, kReady); // hides the chrome
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Back, {}}).accepted);
    app.step(kStart + 16ms, kReady);
    CHECK(player.stopCalls == 1);
    CHECK(player.stopStatus == "Stopped"); // the wording the completion publishes
    CHECK(app.hud() == nullptr);
    CHECK_FALSE(app.snapshot().playerOwnsSurface);
    CHECK(app.snapshot().state.route == "sources");
    // The state a device script reads says the attempt is still being released.
    CHECK(app.sourceStatus() == Application::kStoppingStatus);
    const std::string* status = elementText(app.snapshot(), "sources-status");
    REQUIRE(status != nullptr);
    CHECK(*status == Application::kStoppingStatus);
    removeSources(list);
}

// ---- the browsing surface (milestone E1) ----

namespace {

const debugapi::Element* element(const platform::AppSnapshot& snapshot, const std::string& id) {
    for (const debugapi::Element& e : snapshot.state.elements)
        if (e.id == id) return &e;
    return nullptr;
}

// Two registered, available local sources: a and b, in addition order.
std::filesystem::path sourcesWithTwoMedia(const std::string& name) {
    namespace fs = std::filesystem;
    const fs::path first = fs::temp_directory_path() / ("silo-e1-" + name + "-a.mkv");
    const fs::path second = fs::temp_directory_path() / ("silo-e1-" + name + "-b.mkv");
    std::ofstream(first) << "x";
    std::ofstream(second) << "x";
    const fs::path list = fs::temp_directory_path() / ("silo-e1-" + name + ".json");
    media::SourcesModel model;
    std::string error;
    REQUIRE(model.add(first.string(), error));
    REQUIRE(model.add(second.string(), error));
    REQUIRE(model.save(list.string()).status == media::StoreStatus::Ok);
    return list;
}

void removeTwoMedia(const std::filesystem::path& list) {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::path name = list;
    fs::remove(fs::path(name).replace_extension("-a.mkv"), ec);
    fs::remove(fs::path(name).replace_extension("-b.mkv"), ec);
    fs::remove(list, ec);
}

void press(Application& app, ui::RemoteKey key, std::chrono::milliseconds at) {
    REQUIRE(app.submit({AppCommand::Kind::Key, key, {}}).accepted);
    app.step(kStart + at, kReady);
}

} // namespace

TEST_CASE("home lands on Continue Watching and Recently Added") {
    const auto list = sourcesWithOneMedia("e1-rails");
    auto library = std::make_shared<media::LibraryStore>();
    library->recordProgress("file:/media/film.mkv:1:2", "Film", "/media/film.mkv",
                            media::IdentityStrength::Verified,
                            41LL * 60 * 1'000'000'000 + 12LL * 1'000'000'000,
                            100LL * 60 * 1'000'000'000, 5000);
    StubPlayer player;
    Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
    app.setLibrary(library);

    const platform::AppSnapshot& snap = app.snapshot();
    CHECK(snap.state.route == "home");
    CHECK(snap.state.rails == std::vector<std::string>{"home-cw-rail", "home-ra-rail"});
    CHECK(snap.state.focusedElement == "home-cw-0"); // Continue Watching leads
    CHECK(element(snap, "home-cw-0")->text == "Film");
    CHECK(element(snap, "home-cw-title")->text == "Continue Watching");
    CHECK(element(snap, "home-ra-title")->text == "Recently Added");
    CHECK(element(snap, "home-marquee-title")->text == "Film");
    // Root chrome carries the actions; the old hero action cards are gone.
    CHECK(element(snap, "home-add") == nullptr);
    CHECK(element(snap, "home-sources") == nullptr);
    CHECK(element(snap, "topbar-home") != nullptr);
    CHECK(element(snap, "topbar-sources") != nullptr);
    CHECK(element(snap, "topbar-search") != nullptr);
    CHECK(element(snap, "topbar-ether") != nullptr);
    removeSources(list);
}

TEST_CASE("continue watching shows the resume position and progress") {
    const auto list = sourcesWithOneMedia("e1-cw");
    auto library = std::make_shared<media::LibraryStore>();
    library->recordProgress("file:/media/newest.mkv:1:1", "Newest", "/media/newest.mkv",
                            media::IdentityStrength::Verified,
                            41LL * 60 * 1'000'000'000 + 12LL * 1'000'000'000,
                            100LL * 60 * 1'000'000'000, 5000);
    library->recordProgress("file:/media/older.mkv:1:1", "Older", "/media/older.mkv",
                            media::IdentityStrength::Verified,
                            10LL * 60 * 1'000'000'000, 50LL * 60 * 1'000'000'000, 1000);
    library->recordProgress("file:/media/zero.mkv:1:1", "Zero", "/media/zero.mkv",
                            media::IdentityStrength::Verified, 0, 0, 7000);
    library->recordCompletion("file:/media/done.mkv:1:1", "Done", "/media/done.mkv",
                              10LL * 60 * 1'000'000'000, 9000);
    StubPlayer player;
    Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
    app.setLibrary(library);
    const platform::AppSnapshot& snap = app.snapshot();

    // Most recent unfinished entry first, and a watched one is not there.
    CHECK(element(snap, "home-cw-0")->text == "Newest");
    CHECK(element(snap, "home-cw-1")->text == "Older");
    CHECK(element(snap, "home-cw-2") == nullptr); // zero position and watched both absent
    // The caption is an honest time-left string and the progress bar uses the
    // thumb's usable width (360 - 2 * 10 = 340 px).
    CHECK(element(snap, "home-cw-0-subtitle")->text == "59m left");
    CHECK(element(snap, "home-cw-1-subtitle")->text == "40m left");
    REQUIRE(element(snap, "home-cw-0-progress") != nullptr);
    CHECK(element(snap, "home-cw-0-progress")->w == 140); // 41.2% of 340 px
    removeSources(list);
}

TEST_CASE("an empty library shows an honest empty state and an add entry") {
    StubPlayer player;
    Application app(std::make_unique<ShellRuntime>(kStart), player.binding());
    CHECK(app.snapshot().state.route == "home");
    CHECK(app.snapshot().state.rails.empty()); // no rail built from nothing
    CHECK(app.snapshot().state.focusedElement == "home-add");
    const std::string* empty = elementText(app.snapshot(), "home-marquee-synopsis");
    REQUIRE(empty != nullptr);
    CHECK(*empty == "No titles yet. Add a source to get started.");
    CHECK(element(app.snapshot(), "home-marquee-title")->text.empty());
    REQUIRE(element(app.snapshot(), "home-add") != nullptr);
    // The add entry works from Home, and Back returns to the empty home.
    app.submit({AppCommand::Kind::Key, ui::RemoteKey::Enter, {}});
    app.step(kStart, kReady);
    CHECK(app.snapshot().state.route == "add-source");
    app.submit({AppCommand::Kind::Key, ui::RemoteKey::Back, {}});
    app.step(kStart + 16ms, kReady);
    CHECK(app.snapshot().state.route == "home");
}

TEST_CASE("a rail without ranking data is absent, not synthesised") {
    const auto list = sourcesWithOneMedia("e1-rank");
    auto library = std::make_shared<media::LibraryStore>();
    library->recordProgress("file:/media/a.mkv:1:1", "A", "/media/a.mkv",
                            media::IdentityStrength::Verified,
                            1LL * 60 * 1'000'000'000, 10LL * 60 * 1'000'000'000, 5000);
    library->recordProgress("file:/media/b.mkv:1:1", "B", "/media/b.mkv",
                            media::IdentityStrength::Verified,
                            2LL * 60 * 1'000'000'000, 10LL * 60 * 1'000'000'000, 6000);
    StubPlayer player;
    Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
    app.setLibrary(library);
    // Two data-backed rails; the saved model and the library carry no ranking,
    // so there is no ranked rail (and no "Top 10" title) to see in the state.
    CHECK(app.snapshot().state.rails ==
          std::vector<std::string>{"home-cw-rail", "home-ra-rail"});
    for (const debugapi::Element& e : app.snapshot().state.elements) {
        CHECK(e.id.rfind("home-ranked", 0) != 0);
        CHECK(e.text != "Top 10");
    }
    removeSources(list);
}

TEST_CASE("detail shows only probed facts") {
    const auto list = sourcesWithOneMedia("e1-probe");
    StubPlayer player;
    awaitStartDecision(player);
    player.probeFacts.streams = {
        stream(0, player::StreamKind::Video, "h264"),
        stream(1, player::StreamKind::Audio, "aac", "eng", 6),
        stream(2, player::StreamKind::Audio, "ac3", "fra", 2),
        stream(3, player::StreamKind::Subtitle, "ass", "eng")};
    player.probeFacts.streams[0].width = 1920;
    player.probeFacts.streams[0].height = 1080;
    player.probeFacts.chapters = std::make_shared<const player::ChapterNavigation>(
        std::vector<player::Chapter>{{0, 0, "One"},
                                     {60'000'000'000LL, 120'000'000'000LL, "Two"},
                                     {120'000'000'000LL, 0, "Three"}},
        600'000'000'000LL);
    Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());

    // The rail card opens Detail; nothing has been probed for it yet.
    press(app, ui::RemoteKey::Enter, 0ms);
    REQUIRE(app.snapshot().state.route == "detail");
    CHECK(app.snapshot().state.focusedElement == "detail-play");
    CHECK(element(app.snapshot(), "detail-probe") == nullptr);
    CHECK(element(app.snapshot(), "detail-probe-chapters") == nullptr);

    // Play probes the version, then Back returns to Detail with the facts the
    // probe actually reported.
    press(app, ui::RemoteKey::Enter, 16ms); // Play: the probe is admitted
    app.step(kStart + 32ms, kReady);        // poll reports the inventory and it starts
    CHECK(player.startCalls == 1);
    press(app, ui::RemoteKey::Back, 48ms);   // hide the chrome
    press(app, ui::RemoteKey::Back, 64ms);   // leave playback -> Detail
    REQUIRE(app.snapshot().state.route == "detail");
    CHECK(element(app.snapshot(), "detail-probe-video")->text == "h264 · 1920x1080");
    CHECK(element(app.snapshot(), "detail-probe-audio")->text == "2 audio tracks");
    CHECK(element(app.snapshot(), "detail-probe-subtitles")->text == "1 subtitle track");
    CHECK(element(app.snapshot(), "detail-probe-chapters")->text == "3 chapters");
    removeSources(list);
}

TEST_CASE("the display title comes from the filename parameter and never the token") {
    const std::string signedUrl =
        "https://cdn.example/movies/abc?token=s3cr3t&filename=Rocky%20Balboa.mkv";
    const auto list = sourcesWithUrls("title-param", {signedUrl});
    StubPlayer player;
    Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
    // The card is the viewer's label, not the transport value.
    REQUIRE(element(app.snapshot(), "home-ra-0") != nullptr);
    CHECK(element(app.snapshot(), "home-ra-0")->text == "Rocky Balboa.mkv");
    press(app, ui::RemoteKey::Enter, 0ms);
    REQUIRE(app.snapshot().state.route == "detail");
    CHECK(element(app.snapshot(), "detail-title")->text == "Rocky Balboa.mkv");
    // The transport value stays separate and redacted: the version row still
    // names the delivery path, and no viewer label carries the token.
    const debugapi::Element* version = firstVersionRow(app.snapshot());
    REQUIRE(version != nullptr);
    CHECK(version->text.find("token=***") != std::string::npos);
    for (const debugapi::Element& e : app.snapshot().state.elements)
        CHECK(e.text.find("s3cr3t") == std::string::npos);
    std::error_code ec;
    std::filesystem::remove(list, ec);
}

TEST_CASE("a link with no safe label falls back to the redacted URI") {
    const auto list =
        sourcesWithUrls("title-fallback", {"https://cdn.example?token=s3cr3t"});
    StubPlayer player;
    Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
    REQUIRE(element(app.snapshot(), "home-ra-0") != nullptr);
    CHECK(element(app.snapshot(), "home-ra-0")->text == "https://cdn.example?token=***");
    press(app, ui::RemoteKey::Enter, 0ms);
    REQUIRE(app.snapshot().state.route == "detail");
    CHECK(element(app.snapshot(), "detail-title")->text == "https://cdn.example?token=***");
    for (const debugapi::Element& e : app.snapshot().state.elements)
        CHECK(e.text.find("s3cr3t") == std::string::npos);
    std::error_code ec;
    std::filesystem::remove(list, ec);
}

TEST_CASE("an unavailable version cannot play") {
    namespace fs = std::filesystem;
    const fs::path media = fs::temp_directory_path() / "silo-e1-gone.mkv";
    std::ofstream(media) << "x";
    const fs::path list = fs::temp_directory_path() / "silo-e1-gone.json";
    {
        media::SourcesModel model;
        std::string error;
        REQUIRE(model.add(media.string(), error));
        REQUIRE(model.save(list.string()).status == media::StoreStatus::Ok);
    }
    fs::remove(media); // the saved source no longer resolves
    const ui::FrameTime t0{};
    ShellRuntime rt(t0, list.string());
    CHECK(rt.route() == "home");
    const debugapi::State before = rt.snapshot(0, 0);
    bool sawUnavailable = false;
    for (const debugapi::Element& e : before.elements)
        if (e.id == "home-ra-0-subtitle") sawUnavailable = e.text == "unavailable";
    CHECK(sawUnavailable); // the saved model's fact, not hidden

    REQUIRE(rt.enqueue(ui::RemoteKey::Enter));
    rt.step(t0);
    REQUIRE(rt.route() == "detail");
    CHECK(ui::findElement(rt.root(), "detail-play") == nullptr);
    const ui::Element* row = firstVersionRow(rt);
    REQUIRE(row != nullptr);
    CHECK(row->text.find("source is unavailable") != std::string::npos);
    CHECK_FALSE(row->focusable);
    // Enter cannot start the version that cannot play.
    REQUIRE(rt.enqueue(ui::RemoteKey::Enter));
    rt.step(t0);
    CHECK_FALSE(rt.takePendingOpen().has_value());
    std::error_code ec;
    fs::remove(list, ec);
}

TEST_CASE("back returns to the rail that opened the detail") {
    const auto list = sourcesWithTwoMedia("e1-back");
    StubPlayer player;
    Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
    // Recently Added is newest first: the second saved source is card 0.
    REQUIRE(app.snapshot().state.focusedElement == "home-ra-0");
    press(app, ui::RemoteKey::Right, 0ms);
    REQUIRE(app.snapshot().state.focusedElement == "home-ra-1");
    press(app, ui::RemoteKey::Enter, 16ms);
    REQUIRE(app.snapshot().state.route == "detail");
    press(app, ui::RemoteKey::Back, 32ms);
    CHECK(app.snapshot().state.route == "home");
    CHECK(app.snapshot().state.focusedElement == "home-ra-1"); // the card that opened it
    removeTwoMedia(list);
}

TEST_CASE("rail focus survives the round trip through the player") {
    const auto list = sourcesWithTwoMedia("e1-roundtrip");
    StubPlayer player;
    Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
    press(app, ui::RemoteKey::Right, 0ms);
    REQUIRE(app.snapshot().state.focusedElement == "home-ra-1");
    press(app, ui::RemoteKey::Enter, 16ms); // Detail
    REQUIRE(app.snapshot().state.route == "detail");
    press(app, ui::RemoteKey::Enter, 32ms); // Play the version
    REQUIRE(app.snapshot().playerOwnsSurface);
    press(app, ui::RemoteKey::Back, 48ms); // hide the chrome
    press(app, ui::RemoteKey::Back, 64ms); // leave playback -> Detail
    REQUIRE(app.snapshot().state.route == "detail");
    press(app, ui::RemoteKey::Back, 80ms); // Detail -> Home
    CHECK(app.snapshot().state.route == "home");
    CHECK(app.snapshot().state.focusedElement == "home-ra-1");
    CHECK(app.snapshot().state.rails == std::vector<std::string>{"home-ra-rail"});
    removeTwoMedia(list);
}

TEST_CASE("continue watching resumes through the existing offer") {
    const auto list = sourcesWithOneMedia("e1-resume");
    std::filesystem::path mediaFile = list;
    const std::string mediaPath = mediaFile.replace_extension(".mkv").string();
    const std::string identity = media::mediaIdentity(mediaPath);
    REQUIRE_FALSE(identity.empty());
    constexpr std::int64_t kStoredNs = 41LL * 60 * 1'000'000'000 + 12LL * 1'000'000'000;
    auto library = std::make_shared<media::LibraryStore>();
    library->recordProgress(identity, "Film", media::redactUri(mediaPath),
                            media::IdentityStrength::Verified, kStoredNs,
                            100LL * 60 * 1'000'000'000, 5000);
    StubPlayer player;
    awaitStartDecision(player);
    player.resumeData.identity = identity;
    player.resumeData.positionNs = kStoredNs;
    player.probeFacts.resourceIdentity = identity;
    Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
    app.setLibrary(library);
    // The rail card opens the item's Detail; Detail offers Resume.
    press(app, ui::RemoteKey::Enter, 0ms);
    REQUIRE(app.snapshot().state.route == "detail");
    CHECK(element(app.snapshot(), "detail-resume")->text == "Resume from 41:12");
    REQUIRE(element(app.snapshot(), "detail-play") != nullptr);
    CHECK(element(app.snapshot(), "detail-play")->text == "Resume 0:41:12");
    press(app, ui::RemoteKey::Enter, 16ms); // Resume: explicit exact intent
    CHECK(app.resumePrompt() == nullptr);   // already chosen and verified once
    app.step(kStart + 32ms, kReady);        // the probe reports and resumes
    CHECK(app.resumePrompt() == nullptr);
    CHECK(player.startCalls == 1);
    CHECK(player.startPositionNs == kStoredNs);
    removeSources(list);
}

// ---- remembered tracks (per profile and proven edition) ----

TEST_CASE("a proven track choice persists through the state worker and restores on reopen") {
    const auto list = sourcesWithOneMedia("pref-persist");
    const std::string sourceId = sourceIdForList(list);
    const std::string mediaId = "file:/media/film.mkv:1:2";
    TempStateDir state("persist");
    const media::StateDirectory dir = media::resolveStateDirectoryUnderRoot(state.path.string());
    REQUIRE(dir.durable);
    media::StateWorker worker(dir);

    StubPlayer player;
    awaitStartDecision(player);
    player.probeFacts.streams = trackedStreams();
    player.probeFacts.resourceIdentity = mediaId;
    player.probeFacts.stableTrackIds = {"id-eng", "id-fra", "id-sub"};
    Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
    app.setPreferenceSink([&](const media::TrackPreference& preference) {
        worker.savePreference(preference);
    });
    probeAttempt(app, player);
    REQUIRE(app.hud() != nullptr);
    openChooser(app, player, "player-hud-audio");
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Down, {}}).accepted);
    app.step(kStart + 48ms, kReady);
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Enter, {}}).accepted);
    app.step(kStart + 64ms, kReady);
    REQUIRE(player.audioPicks == std::vector<int>{2});
    CHECK(player.audioSelection.state == player::AudioSelectionState::Applied);

    // Only after the session proved it applied does the worker persist it.
    const std::optional<media::StateResult> savedResult = waitStateResult(worker);
    REQUIRE(savedResult.has_value());
    CHECK(savedResult->outcome == media::StateOutcome::Applied);
    REQUIRE(savedResult->library != nullptr);
    const media::TrackPreference* saved = savedResult->library->findPreference(
        mediaId, sourceId, media::TrackKind::Audio);
    REQUIRE(saved != nullptr);
    CHECK(saved->profileScope == media::kLocalProfileScope);
    CHECK(saved->identityStrength == media::IdentityStrength::Verified);
    CHECK(saved->stableTrackId == "id-fra");
    CHECK(saved->language == "fra");
    CHECK(saved->codec == "ac3");
    CHECK_FALSE(saved->explicitOff);
    CHECK(saved->selectionRevision > 0);

    // Reopen the same edition: the saved choice is restored on start.
    StubPlayer reopened;
    awaitStartDecision(reopened);
    reopened.probeFacts.streams = trackedStreams();
    reopened.probeFacts.resourceIdentity = mediaId;
    reopened.probeFacts.stableTrackIds = {"id-eng", "id-fra", "id-sub"};
    Application reopenedApp(std::make_unique<ShellRuntime>(kStart, list.string()),
                            reopened.binding());
    reopenedApp.setLibrary(savedResult->library);
    probeAttempt(reopenedApp, reopened);
    CHECK(reopened.startCalls == 1);
    CHECK(reopened.startAudioIndex == 2);
    CHECK(reopened.startedAudio == std::vector<int>{2});
    const json evidence = playerJson(reopenedApp);
    CHECK(evidence["tracks"]["preference"]["restored"] == true);
    CHECK(evidence["tracks"]["preference"]["reason"] == "unique-stable-id");
    CHECK(evidence["tracks"]["preference"]["sourceId"] == sourceId);
    CHECK(evidence["tracks"]["preference"]["kind"] == "audio");
    CHECK(evidence["tracks"]["preference"]["stableTrackId"] == "id-fra");
    CHECK(evidence["tracks"]["preference"]["applied"] == true);
    // One brief non-blocking notice after the track is active; focus is not
    // stolen by it.
    REQUIRE(reopenedApp.playbackNotice() != nullptr);
    CHECK(reopenedApp.playbackNotice()->kind == platform::PlaybackNoticeKind::Success);
    CHECK(reopenedApp.playbackNotice()->reasonCode == "preference_restored");
    CHECK(reopenedApp.playbackNotice()->text == "Restored saved audio choice");
    CHECK(reopenedApp.snapshot().state.focusedElement == "player-hud-play");
    removeSources(list);
}

TEST_CASE("reordered probe streams still restore by stable track id") {
    const auto list = sourcesWithOneMedia("pref-reorder");
    const std::string sourceId = sourceIdForList(list);
    const std::string mediaId = "file:/media/film.mkv:1:2";
    auto library = std::make_shared<media::LibraryStore>();
    REQUIRE(library->recordPreference(
        audioPreference(sourceId, mediaId, "eng", "aac", "id-b")));

    StubPlayer player;
    awaitStartDecision(player);
    // Two tracks with the same fingerprint, reordered and renumbered: only the
    // stable id can pick the saved one.
    player.probeFacts.streams = {stream(7, player::StreamKind::Audio, "aac", "eng", 6),
                                 stream(9, player::StreamKind::Audio, "aac", "eng", 6)};
    player.probeFacts.stableTrackIds = {"id-a", "id-b"};
    player.probeFacts.resourceIdentity = mediaId;
    Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
    app.setLibrary(library);
    probeAttempt(app, player);
    CHECK(player.startCalls == 1);
    CHECK(player.startAudioIndex == 9);
    CHECK(player.startedAudio == std::vector<int>{9});
    const json evidence = playerJson(app);
    CHECK(evidence["tracks"]["preference"]["restored"] == true);
    CHECK(evidence["tracks"]["preference"]["reason"] == "unique-stable-id");
    CHECK(evidence["tracks"]["preference"]["stableTrackId"] == "id-b");
    removeSources(list);
}

TEST_CASE("a missing saved audio track keeps the viewer in the chooser with a named reason") {
    const auto list = sourcesWithOneMedia("pref-missing");
    const std::string sourceId = sourceIdForList(list);
    const std::string mediaId = "file:/media/film.mkv:1:2";
    auto library = std::make_shared<media::LibraryStore>();
    REQUIRE(library->recordPreference(
        audioPreference(sourceId, mediaId, "fra", "ac3", "id-gone")));

    StubPlayer player;
    awaitStartDecision(player);
    player.probeFacts.streams = trackedStreams();
    player.probeFacts.stableTrackIds = {"id-eng", "id-fra", "id-sub"};
    player.probeFacts.resourceIdentity = mediaId;
    Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
    app.setLibrary(library);
    std::vector<media::TrackPreference> saved;
    app.setPreferenceSink([&](const media::TrackPreference& p) { saved.push_back(p); });
    probeAttempt(app, player);
    // No silent fallback to another track: the chooser is the decision point.
    CHECK(player.startCalls == 0);
    REQUIRE(app.hud() != nullptr);
    CHECK(app.snapshot().state.ui.hudMenu == "audio");
    CHECK(app.snapshot().state.state == "audio");
    CHECK(app.sourceStatus().find("missing") != std::string::npos);
    const json evidence = playerJson(app);
    CHECK(evidence["tracks"]["preference"]["restored"] == false);
    CHECK(evidence["tracks"]["preference"]["reason"] == "track-missing");
    CHECK(saved.empty()); // the failed restore never overwrites the preference
    CHECK(app.playbackNotice() == nullptr); // never announced before a track is active
    removeSources(list);
}

TEST_CASE("an ambiguous fingerprint does not auto-select and does not overwrite") {
    const auto list = sourcesWithOneMedia("pref-ambiguous");
    const std::string sourceId = sourceIdForList(list);
    const std::string mediaId = "file:/media/film.mkv:1:2";
    auto library = std::make_shared<media::LibraryStore>();
    REQUIRE(library->recordPreference(audioPreference(sourceId, mediaId, "eng", "aac")));

    StubPlayer player;
    awaitStartDecision(player);
    player.probeFacts.streams = {stream(1, player::StreamKind::Audio, "aac", "eng", 6),
                                 stream(2, player::StreamKind::Audio, "aac", "eng", 2)};
    player.probeFacts.resourceIdentity = mediaId;
    Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
    app.setLibrary(library);
    std::vector<media::TrackPreference> saved;
    app.setPreferenceSink([&](const media::TrackPreference& p) { saved.push_back(p); });
    probeAttempt(app, player);
    CHECK(player.startCalls == 0);
    CHECK(app.snapshot().state.ui.hudMenu == "audio");
    CHECK(app.sourceStatus().find("more than one") != std::string::npos);
    const json evidence = playerJson(app);
    CHECK(evidence["tracks"]["preference"]["restored"] == false);
    CHECK(evidence["tracks"]["preference"]["reason"] == "ambiguous-fingerprint");
    CHECK(saved.empty());
    CHECK(app.playbackNotice() == nullptr);
    removeSources(list);
}

TEST_CASE("a different edition, sourceId, profile or strength never inherits a track choice") {
    const auto list = sourcesWithOneMedia("pref-isolation");
    const std::string sourceId = sourceIdForList(list);
    const std::string mediaId = "file:/media/film.mkv:new";

    const auto openWith = [&](const media::TrackPreference& preference,
                              const std::string& profileScope,
                              const std::string& expectedReason) {
        auto library = std::make_shared<media::LibraryStore>();
        REQUIRE(library->recordPreference(preference));
        StubPlayer player;
        awaitStartDecision(player);
        player.probeFacts.streams = trackedStreams();
        player.probeFacts.stableTrackIds = {"id-eng", "id-fra", "id-sub"};
        player.probeFacts.resourceIdentity = mediaId;
        Application app(std::make_unique<ShellRuntime>(kStart, list.string()),
                        player.binding());
        app.setLibrary(library);
        if (!profileScope.empty()) app.setProfileScope(profileScope);
        probeAttempt(app, player);
        CHECK(player.startCalls == 1);
        CHECK(player.startAudioIndex == -1); // the planned route, never the saved one
        const json evidence = playerJson(app);
        CHECK(evidence["tracks"]["preference"]["restored"] == false);
        CHECK(evidence["tracks"]["preference"]["reason"] == expectedReason);
    };

    // Another edition (different media identity) under the same link.
    openWith(audioPreference(sourceId, "file:/media/film.mkv:old", "fra", "ac3", "id-fra"),
             "", "edition-mismatch");
    // The same bytes under a different saved link.
    openWith(audioPreference("src-other", mediaId, "fra", "ac3", "id-fra"), "", "source-mismatch");
    // The same edition under another profile scope.
    media::TrackPreference otherProfile =
        audioPreference(sourceId, mediaId, "fra", "ac3", "id-fra");
    otherProfile.profileScope = "profile-other";
    openWith(otherProfile, "", "profile-mismatch");
    // The same locator saved under weak evidence is not the verified edition.
    media::TrackPreference weak = audioPreference(sourceId, mediaId, "fra", "ac3", "id-fra");
    weak.identityStrength = media::IdentityStrength::Uncertain;
    openWith(weak, "", "edition-mismatch");
    removeSources(list);
}

TEST_CASE("a saved track restores under its own profile scope and not under another") {
    const auto list = sourcesWithOneMedia("pref-profile");
    const std::string sourceId = sourceIdForList(list);
    const std::string mediaId = "file:/media/film.mkv:1:2";
    media::TrackPreference preference =
        audioPreference(sourceId, mediaId, "fra", "ac3", "id-fra");
    preference.profileScope = "profile-7";
    auto library = std::make_shared<media::LibraryStore>();
    REQUIRE(library->recordPreference(preference));

    StubPlayer player;
    awaitStartDecision(player);
    player.probeFacts.streams = trackedStreams();
    player.probeFacts.stableTrackIds = {"id-eng", "id-fra", "id-sub"};
    player.probeFacts.resourceIdentity = mediaId;
    Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
    app.setLibrary(library);
    app.setProfileScope("profile-7");
    probeAttempt(app, player);
    CHECK(player.startCalls == 1);
    CHECK(player.startAudioIndex == 2);
    const json evidence = playerJson(app);
    CHECK(evidence["tracks"]["preference"]["restored"] == true);
    // The evidence names source attributes, never receiver confirmation.
    CHECK(evidence["tracks"]["preference"]["stableTrackId"] == "id-fra");
    removeSources(list);
}

TEST_CASE("a remembered audio choice never answers the resume question") {
    constexpr std::int64_t kStoredNs = 41 * 60'000'000'000LL + 12'000'000'000LL;
    const auto list = sourcesWithOneMedia("pref-resume");
    const std::string sourceId = sourceIdForList(list);
    const std::string mediaId = "file:/media/film.mkv:1:2";
    auto library = std::make_shared<media::LibraryStore>();
    REQUIRE(library->recordPreference(
        audioPreference(sourceId, mediaId, "fra", "ac3", "id-fra")));

    StubPlayer player;
    awaitStartDecision(player);
    player.probeFacts.streams = trackedStreams();
    player.probeFacts.stableTrackIds = {"id-eng", "id-fra", "id-sub"};
    player.probeFacts.resourceIdentity = mediaId;
    player.resumeData.identity = mediaId;
    player.resumeData.positionNs = kStoredNs;
    Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
    app.setLibrary(library);
    probeAttempt(app, player);
    // The resume offer still decides the start; the saved track only fills the
    // audio answer, and no notice appears while nothing is active.
    REQUIRE(app.resumePrompt() != nullptr);
    CHECK(player.startCalls == 0);
    CHECK(app.playbackNotice() == nullptr);
    const json offered = playerJson(app);
    CHECK(offered["tracks"]["preference"]["restored"] == true);
    CHECK(offered["tracks"]["preference"]["applied"].is_null());
    CHECK(player.startAudioIndex == -2); // start never called

    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Enter, {}}).accepted);
    app.step(kStart + 32ms, kReady);
    CHECK(player.startCalls == 1);
    CHECK(player.startPositionNs == kStoredNs); // the viewer's resume answer
    CHECK(player.startAudioIndex == 2);         // and the saved audio choice
    REQUIRE(app.playbackNotice() != nullptr);
    CHECK(app.playbackNotice()->reasonCode == "preference_restored");
    removeSources(list);
}

TEST_CASE("explicit subtitle Off is stored and restored distinctly from no preference") {
    const auto list = sourcesWithOneMedia("pref-suboff");
    const std::string sourceId = sourceIdForList(list);
    const std::string mediaId = "file:/media/film.mkv:1:2";

    StubPlayer player;
    awaitStartDecision(player);
    player.probeFacts.streams = trackedStreams();
    player.probeFacts.stableTrackIds = {"id-eng", "id-fra", "id-sub"};
    player.probeFacts.resourceIdentity = mediaId;
    player.subtitleSelection = player::SelectionResult{3, 3, 1, true, {}};
    Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
    std::vector<media::TrackPreference> saved;
    app.setPreferenceSink([&](const media::TrackPreference& p) { saved.push_back(p); });
    probeAttempt(app, player);
    REQUIRE(app.hud() != nullptr);
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Right, {}}).accepted);
    app.step(kStart + 16ms, kReady);
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Right, {}}).accepted);
    app.step(kStart + 32ms, kReady);
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Right, {}}).accepted);
    app.step(kStart + 48ms, kReady);
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Enter, {}}).accepted);
    app.step(kStart + 64ms, kReady);
    REQUIRE(app.snapshot().state.ui.hudMenu == "subtitles");
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Up, {}}).accepted);
    app.step(kStart + 80ms, kReady);
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Enter, {}}).accepted);
    app.step(kStart + 96ms, kReady);
    REQUIRE(player.subtitlesOffPicks == 1);
    REQUIRE(saved.size() == 1);
    CHECK(saved[0].kind == media::TrackKind::Subtitle);
    CHECK(saved[0].explicitOff);
    CHECK(saved[0].sourceId == sourceId);
    CHECK(saved[0].mediaId == mediaId);
    CHECK(saved[0].stableTrackId.empty());
    CHECK(saved[0].codec.empty());
    CHECK(saved[0].selectionRevision > 0);

    auto library = std::make_shared<media::LibraryStore>();
    REQUIRE(library->recordPreference(saved[0]));

    StubPlayer reopened;
    awaitStartDecision(reopened);
    reopened.probeFacts.streams = trackedStreams();
    reopened.probeFacts.stableTrackIds = {"id-eng", "id-fra", "id-sub"};
    reopened.probeFacts.resourceIdentity = mediaId;
    Application reopenedApp(std::make_unique<ShellRuntime>(kStart, list.string()),
                            reopened.binding());
    reopenedApp.setLibrary(library);
    probeAttempt(reopenedApp, reopened);
    CHECK(reopened.subtitlesOffPicks == 1);
    CHECK(reopened.subtitlePicks.empty());
    const json offEvidence = playerJson(reopenedApp);
    CHECK(offEvidence["tracks"]["preference"]["restored"] == true);
    CHECK(offEvidence["tracks"]["preference"]["reason"] == "explicit-off");
    CHECK(offEvidence["tracks"]["preference"]["kind"] == "subtitle");
    CHECK(offEvidence["tracks"]["preference"]["explicitOff"] == true);
    CHECK(offEvidence["tracks"]["preference"]["applied"] == true);
    REQUIRE(reopenedApp.playbackNotice() != nullptr);
    CHECK(reopenedApp.playbackNotice()->text == "Restored saved subtitles off");

    // No preference at all: nothing is turned off and the evidence stays
    // distinct from an explicit Off.
    StubPlayer plain;
    awaitStartDecision(plain);
    plain.probeFacts.streams = trackedStreams();
    plain.probeFacts.stableTrackIds = {"id-eng", "id-fra", "id-sub"};
    plain.probeFacts.resourceIdentity = mediaId;
    Application plainApp(std::make_unique<ShellRuntime>(kStart, list.string()), plain.binding());
    probeAttempt(plainApp, plain);
    CHECK(plain.subtitlesOffPicks == 0);
    CHECK(plain.subtitlePicks.empty());
    const json none = playerJson(plainApp);
    CHECK(none["tracks"]["preference"]["subtitle"]["restored"] == false);
    CHECK(none["tracks"]["preference"]["subtitle"]["reason"] == "no-preference");
    CHECK(none["tracks"]["preference"]["subtitle"]["explicitOff"].is_null());
    removeSources(list);
}

TEST_CASE("a start acknowledgement without observed playback commits no remembered audio choice") {
    const auto list = sourcesWithOneMedia("pref-ack-not-playing");
    const std::string mediaId = "file:/media/film.mkv:1:2";
    const std::string sourceId = sourceIdForList(list);
    StubPlayer player;
    awaitStartDecision(player);
    player.playingObserved = false;
    player.probeFacts.streams = flacPlusAlternateStreams();
    player.probeFacts.resourceIdentity = mediaId;
    player.probeFacts.audioChoiceRequired = true;
    Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
    std::vector<media::TrackPreference> saved;
    app.setPreferenceSink([&](const media::TrackPreference& p) { saved.push_back(p); });
    probeAttempt(app, player);
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Enter, {}}).accepted);
    app.step(kStart + 32ms, kReady);
    REQUIRE(player.startCalls == 1);
    CHECK(player.startAudioIndex == 2);
    // TransportAccepted is not ObservedApplied: no durable write, no success
    // notice, and the evidence still says applied is null.
    CHECK(saved.empty());
    CHECK(app.playbackNotice() == nullptr);
    CHECK(playerJson(app)["tracks"]["preference"]["applied"].is_null());
    // The firmware PLAYING observation is the proof that commits it.
    player.playingObserved = true;
    app.step(kStart + 48ms, kReady);
    REQUIRE(saved.size() == 1);
    CHECK(saved[0].kind == media::TrackKind::Audio);
    CHECK(saved[0].mediaId == mediaId);
    CHECK(saved[0].sourceId == sourceId);
    CHECK(saved[0].identityStrength == media::IdentityStrength::Verified);
    CHECK(saved[0].language == "fra");
    CHECK(saved[0].codec == "aac");
    CHECK(playerJson(app)["tracks"]["preference"]["applied"] == true);
    removeSources(list);
}

TEST_CASE("a restored audio choice is announced only after observed playback") {
    const auto list = sourcesWithOneMedia("pref-restore-not-playing");
    const std::string mediaId = "file:/media/film.mkv:1:2";
    const std::string sourceId = sourceIdForList(list);
    auto library = std::make_shared<media::LibraryStore>();
    REQUIRE(library->recordPreference(audioPreference(sourceId, mediaId, "fra", "ac3", "id-fra")));
    StubPlayer player;
    awaitStartDecision(player);
    player.playingObserved = false;
    player.probeFacts.streams = trackedStreams();
    player.probeFacts.stableTrackIds = {"id-eng", "id-fra", "id-sub"};
    player.probeFacts.resourceIdentity = mediaId;
    Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
    app.setLibrary(library);
    std::vector<media::TrackPreference> saved;
    app.setPreferenceSink([&](const media::TrackPreference& p) { saved.push_back(p); });
    probeAttempt(app, player);
    CHECK(player.startCalls == 1);
    CHECK(player.startAudioIndex == 2);
    const json pending = playerJson(app);
    CHECK(pending["tracks"]["preference"]["restored"] == true);
    CHECK(pending["tracks"]["preference"]["applied"].is_null());
    CHECK(app.playbackNotice() == nullptr);
    CHECK(saved.empty()); // restoring never writes a duplicate preference
    player.playingObserved = true;
    app.step(kStart + 32ms, kReady);
    CHECK(playerJson(app)["tracks"]["preference"]["applied"] == true);
    REQUIRE(app.playbackNotice() != nullptr);
    CHECK(app.playbackNotice()->reasonCode == "preference_restored");
    CHECK(app.playbackNotice()->text == "Restored saved audio choice");
    CHECK(saved.empty());
    removeSources(list);
}

TEST_CASE("an uncertain probe identity never auto-restores a saved track choice") {
    const auto list = sourcesWithOneMedia("pref-uncertain-identity");
    const std::string mediaId = "file:/media/film.mkv:1:2";
    const std::string sourceId = sourceIdForList(list);
    auto library = std::make_shared<media::LibraryStore>();
    media::TrackPreference savedPref = audioPreference(sourceId, mediaId, "fra", "ac3", "id-fra");
    savedPref.identityStrength = media::IdentityStrength::Uncertain;
    REQUIRE(library->recordPreference(savedPref));
    StubPlayer player;
    awaitStartDecision(player);
    player.probeFacts.identityStrength = media::IdentityStrength::Uncertain;
    player.probeFacts.streams = trackedStreams();
    player.probeFacts.stableTrackIds = {"id-eng", "id-fra", "id-sub"};
    player.probeFacts.resourceIdentity = mediaId;
    Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
    app.setLibrary(library);
    std::vector<media::TrackPreference> saved;
    app.setPreferenceSink([&](const media::TrackPreference& p) { saved.push_back(p); });
    probeAttempt(app, player);
    CHECK(player.startCalls == 1);
    CHECK(player.startAudioIndex == -1); // the planned route, never the saved one
    const json evidence = playerJson(app);
    CHECK(evidence["tracks"]["preference"]["restored"] == false);
    CHECK(evidence["tracks"]["preference"]["reason"] == "identity-uncertain");
    CHECK(saved.empty());
    removeSources(list);
}

TEST_CASE("refused, pending or failed audio choices are never stored") {
    const std::string mediaId = "file:/media/film.mkv:1:2";
    {
        const auto list = sourcesWithOneMedia("pref-refused-audio");
        StubPlayer player;
        awaitStartDecision(player);
        player.probeFacts.streams = trackedStreams();
        player.probeFacts.resourceIdentity = mediaId;
        Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
        std::vector<media::TrackPreference> saved;
        app.setPreferenceSink([&](const media::TrackPreference& p) { saved.push_back(p); });
        probeAttempt(app, player);
        openChooser(app, player, "player-hud-audio");
        REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Down, {}}).accepted);
        app.step(kStart + 48ms, kReady);
        player.refusalReason = "audio track 2 is not the routed one";
        REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Enter, {}}).accepted);
        app.step(kStart + 64ms, kReady);
        REQUIRE(player.audioPicks == std::vector<int>{2});
        CHECK(player.audioSelection.state == player::AudioSelectionState::Refused);
        CHECK(saved.empty());
        removeSources(list);
    }
    {
        // Pending, restoring and failed transactions never persist either.
        const auto list = sourcesWithOneMedia("pref-unproven-audio");
        StubPlayer player;
        awaitStartDecision(player);
        player.probeFacts.streams = trackedStreams();
        player.probeFacts.resourceIdentity = mediaId;
        Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
        std::vector<media::TrackPreference> saved;
        app.setPreferenceSink([&](const media::TrackPreference& p) { saved.push_back(p); });
        probeAttempt(app, player);
        player.audioSelection =
            player::AudioSelectionResult{7, 2, 1, player::AudioSelectionState::Pending, {}};
        app.step(kStart + 32ms, kReady);
        CHECK(saved.empty());
        player.audioSelection =
            player::AudioSelectionResult{7, 2, 1, player::AudioSelectionState::Restoring, {}};
        app.step(kStart + 48ms, kReady);
        CHECK(saved.empty());
        player.audioSelection =
            player::AudioSelectionResult{7, 2, 1, player::AudioSelectionState::Failed,
                                         "rollback failed"};
        app.step(kStart + 64ms, kReady);
        CHECK(saved.empty());
        removeSources(list);
    }
    {
        // A refused pre-play audio start is not a proven choice either.
        const auto list = sourcesWithOneMedia("pref-refused-start");
        StubPlayer player;
        awaitStartDecision(player);
        player.probeFacts.streams = flacPlusAlternateStreams();
        player.probeFacts.resourceIdentity = mediaId;
        player.probeFacts.audioChoiceRequired = true;
        player.startRefusalReason = "chosen audio track 2 has no route";
        Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
        std::vector<media::TrackPreference> saved;
        app.setPreferenceSink([&](const media::TrackPreference& p) { saved.push_back(p); });
        probeAttempt(app, player);
        REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Enter, {}}).accepted);
        app.step(kStart + 32ms, kReady);
        CHECK(player.startCalls == 1);
        CHECK(player.startedAudio.empty());
        CHECK(saved.empty());
        removeSources(list);
    }
}

TEST_CASE("refused or unproven subtitle choices are never stored") {
    const auto list = sourcesWithOneMedia("pref-subtitle-unproven");
    const std::string mediaId = "file:/media/film.mkv:1:2";
    StubPlayer player;
    awaitStartDecision(player);
    player.probeFacts.streams = trackedStreams();
    player.probeFacts.resourceIdentity = mediaId;
    Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
    std::vector<media::TrackPreference> saved;
    app.setPreferenceSink([&](const media::TrackPreference& p) { saved.push_back(p); });
    probeAttempt(app, player);
    REQUIRE(app.hud() != nullptr);
    // Open the subtitle chooser: Off is row 0, the ASS stream row 1.
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Right, {}}).accepted);
    app.step(kStart + 16ms, kReady);
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Right, {}}).accepted);
    app.step(kStart + 32ms, kReady);
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Right, {}}).accepted);
    app.step(kStart + 48ms, kReady);
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Enter, {}}).accepted);
    app.step(kStart + 64ms, kReady);
    REQUIRE(app.snapshot().state.ui.hudMenu == "subtitles");
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Down, {}}).accepted);
    app.step(kStart + 80ms, kReady);
    player.refusalReason = "subtitle codec is not supported";
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Enter, {}}).accepted);
    app.step(kStart + 96ms, kReady);
    REQUIRE(player.subtitlePicks == std::vector<int>{3});
    CHECK(saved.empty());

    // Admitted but not proven applied: still nothing is stored.
    player.refusalReason.clear();
    player.admitUnprovenSubtitle = true;
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Enter, {}}).accepted);
    app.step(kStart + 112ms, kReady);
    REQUIRE(app.snapshot().state.ui.hudMenu == "subtitles");
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Down, {}}).accepted);
    app.step(kStart + 128ms, kReady);
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Enter, {}}).accepted);
    app.step(kStart + 144ms, kReady);
    REQUIRE(player.subtitlePicks == std::vector<int>{3, 3});
    CHECK(saved.empty());
    CHECK(player.subtitleSelection.appliedKnown == false);

    // Once the session proves that same selection applied, it is stored.
    player.subtitleSelection.applied = 3;
    player.subtitleSelection.appliedKnown = true;
    app.step(kStart + 160ms, kReady);
    REQUIRE(saved.size() == 1);
    CHECK(saved[0].kind == media::TrackKind::Subtitle);
    CHECK_FALSE(saved[0].explicitOff);
    CHECK(saved[0].codec == "ass");
    removeSources(list);
}

// ---- owner ruling 9: Back decides by what is on screen ----

namespace {

class ScopedEnv {
public:
    ScopedEnv(const char* name, const char* value) : name_(name) {
        if (const char* old = std::getenv(name)) previous_ = old;
        if (value)
            ::setenv(name_.c_str(), value, 1);
        else
            ::unsetenv(name_.c_str());
    }
    ~ScopedEnv() {
        if (previous_)
            ::setenv(name_.c_str(), previous_->c_str(), 1);
        else
            ::unsetenv(name_.c_str());
    }

private:
    std::string name_;
    std::optional<std::string> previous_;
};

player::StreamInfo dolbyVisionVideo(int profile, bool elPresent) {
    player::StreamInfo video = stream(0, player::StreamKind::Video, "hevc");
    video.hasDovi = true;
    video.dovi.profile = profile;
    video.dovi.elPresent = elPresent;
    video.dovi.blPresent = true;
    video.dovi.rpuPresent = true;
    video.dovi.blSignalCompatibilityId = profile == 8 ? 1 : 6;
    return video;
}

} // namespace

TEST_CASE("Back with a track sheet open closes the sheet only") {
    const auto list = sourcesWithOneMedia("back-sheet");
    StubPlayer player;
    awaitStartDecision(player);
    player.probeFacts.streams = trackedStreams();
    Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
    probeAttempt(app, player);
    REQUIRE(app.hud() != nullptr);
    openChooser(app, player, "player-hud-audio");
    REQUIRE(app.snapshot().state.ui.hudMenu == "audio");

    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Back, {}}).accepted);
    app.step(kStart + 48ms, kReady);
    CHECK(app.snapshot().state.ui.hudMenu == "none");
    CHECK(app.hud() != nullptr);
    CHECK(app.hud()->visible());
    CHECK(player.stopCalls == 0);
    CHECK(player.audioPicks.empty());
    CHECK(app.snapshot().state.route == "player");
    removeSources(list);
}

TEST_CASE("Back with the interactive HUD visible hides the chrome, not playback") {
    const auto list = sourcesWithOneMedia("back-hud");
    StubPlayer player;
    Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
    openAttempt(app, player);
    REQUIRE(app.hud() != nullptr);
    CHECK(app.hud()->visible());

    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Back, {}}).accepted);
    app.step(kStart + 16ms, kReady);
    CHECK_FALSE(app.hud()->visible());
    CHECK(player.stopCalls == 0);
    CHECK(app.snapshot().playerOwnsSurface);
    CHECK(app.snapshot().state.route == "player");
    removeSources(list);
}

TEST_CASE("Back with only a notice on screen leaves playback") {
    const auto list = sourcesWithOneMedia("back-notice");
    StubPlayer player;
    awaitStartDecision(player);
    player.probeFacts.streams = trackedStreams();
    player.audioSelection.activeIndex = 1;
    player.refusalReason = "audio track 2 is not the routed one";
    Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
    probeAttempt(app, player);
    REQUIRE(app.hud() != nullptr);
    openChooser(app, player, "player-hud-audio");
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Down, {}}).accepted);
    app.step(kStart + 48ms, kReady);
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Enter, {}}).accepted);
    app.step(kStart + 64ms, kReady);
    REQUIRE(app.playbackNotice() != nullptr);

    // Idle hides the interactive chrome while the notice stays on screen.
    app.step(kStart + 6000ms, kReady);
    REQUIRE(app.hud() != nullptr);
    CHECK_FALSE(app.hud()->visible());
    REQUIRE(app.playbackNotice() != nullptr);
    CHECK(app.playbackNotice()->kind == platform::PlaybackNoticeKind::Refusal);
    CHECK(app.snapshot().state.ui.hudVisible == false);

    // The notice is not a Back target: with no HUD on screen Back leaves.
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Back, {}}).accepted);
    app.step(kStart + 6016ms, kReady);
    CHECK(player.stopCalls == 1);
    CHECK(app.hud() == nullptr);
    CHECK(app.playbackNotice() == nullptr);
    CHECK(app.snapshot().state.route == "sources");
    removeSources(list);
}

TEST_CASE("Back during probing dismisses the visible HUD before cancelling the open") {
    const auto list = sourcesWithOneMedia("back-probe-hud");
    StubPlayer player;
    player.openState = PlayerBinding::OpenState::Probing;
    player.pollState = PlayerBinding::OpenState::Probing;
    Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
    openAttempt(app, player);
    REQUIRE(app.hud() != nullptr);
    CHECK(app.hud()->visible());
    CHECK(player.stopCalls == 0);

    // One physical Back dismisses the visible interactive chrome only.
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Back, {}}).accepted);
    app.step(kStart + 16ms, kReady);
    REQUIRE(app.hud() != nullptr);
    CHECK_FALSE(app.hud()->visible());
    CHECK(player.stopCalls == 0);
    CHECK(app.snapshot().state.route == "player");
    CHECK(app.snapshot().playerOwnsSurface);

    // The next Back, with no interactive layer left, cancels probing and
    // restores the Sources focus.
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Back, {}}).accepted);
    app.step(kStart + 32ms, kReady);
    CHECK(player.stopCalls == 1);
    CHECK(app.hud() == nullptr);
    CHECK(app.snapshot().state.route == "sources");
    CHECK(app.snapshot().state.focusedElement == "source-0");
    CHECK_FALSE(app.snapshot().playerOwnsSurface);
    removeSources(list);
}

TEST_CASE("Back during a start audio chooser closes the sheet before the chrome") {
    const auto list = sourcesWithOneMedia("back-audio-chooser");
    StubPlayer player;
    awaitStartDecision(player);
    player.probeFacts.streams = flacPlusAlternateStreams();
    player.probeFacts.audioChoiceRequired = true;
    Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
    probeAttempt(app, player);
    REQUIRE(app.hud() != nullptr);
    REQUIRE(app.snapshot().state.ui.hudMenu == "audio");
    // The chooser is the top sheet: Back closes it without starting anything
    // and without leaving the attempt open on a dead decision.
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Back, {}}).accepted);
    app.step(kStart + 32ms, kReady);
    CHECK(app.snapshot().state.ui.hudMenu == "none");
    CHECK(app.hud() == nullptr);
    CHECK(player.stopCalls == 1);
    CHECK(player.startCalls == 0);
    CHECK(app.snapshot().state.route == "sources");
    CHECK(app.snapshot().state.focusedElement == "source-0");
    removeSources(list);
}

TEST_CASE("Back at Home requests the platform exit flow") {
    StubPlayer player;
    Application app(std::make_unique<ShellRuntime>(kStart), player.binding());
    CHECK(app.snapshot().state.route == "home");
    CHECK_FALSE(app.exitRequested());

    // Back from Sources returns to Home without requesting exit.
    openSources(app);
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Back, {}}).accepted);
    app.step(kStart, kReady);
    CHECK(app.snapshot().state.route == "home");
    CHECK_FALSE(app.exitRequested());

    // Back on the landing route requests exit instead of a staying message.
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Back, {}}).accepted);
    app.step(kStart + 16ms, kReady);
    CHECK(app.exitRequested());
    CHECK(app.snapshot().state.route == "home");
    CHECK(app.sourceStatus().find("Already at home") == std::string::npos);
}

TEST_CASE("leaving playback restores focus to the played version and Home card") {
    const auto list = sourcesWithOneMedia("back-focus");
    StubPlayer player;
    Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
    REQUIRE(app.snapshot().state.focusedElement == "home-ra-0");
    press(app, ui::RemoteKey::Enter, 0ms); // Home card -> Detail
    REQUIRE(app.snapshot().state.route == "detail");
    CHECK(app.snapshot().state.focusedElement == "detail-play");
    press(app, ui::RemoteKey::Down, 16ms);
    const std::string playedRow = app.snapshot().state.focusedElement;
    REQUIRE(playedRow.rfind("version-row-", 0) == 0);
    press(app, ui::RemoteKey::Enter, 32ms); // Play that exact version
    REQUIRE(app.snapshot().playerOwnsSurface);
    press(app, ui::RemoteKey::Back, 48ms); // hide the chrome
    press(app, ui::RemoteKey::Back, 64ms); // leave playback -> Detail
    CHECK(player.stopCalls == 1);
    REQUIRE(app.snapshot().state.route == "detail");
    CHECK(app.snapshot().state.focusedElement == playedRow);
    press(app, ui::RemoteKey::Back, 80ms); // Detail -> Home
    REQUIRE(app.snapshot().state.route == "home");
    CHECK(app.snapshot().state.focusedElement == "home-ra-0");
    removeSources(list);
}

// ---- owner ruling 2: Dolby Vision Profile 7 enhancement layer refusal ----

TEST_CASE("Dolby Vision Profile 7 with an enhancement layer is refused at the start decision") {
    ScopedEnv flag(Application::kDolbyVisionP7RawFlag, nullptr);
    const auto list = sourcesWithOneMedia("dv-p7-refused");
    StubPlayer player;
    awaitStartDecision(player);
    player.probeFacts.streams = {dolbyVisionVideo(7, true),
                                 stream(1, player::StreamKind::Audio, "aac", "eng", 2)};
    Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
    // Open the version from Detail, as the viewer does before choosing another.
    press(app, ui::RemoteKey::Enter, 0ms); // Home card -> Detail
    REQUIRE(app.snapshot().state.route == "detail");
    press(app, ui::RemoteKey::Down, 16ms);
    const std::string dvRow = app.snapshot().state.focusedElement;
    REQUIRE(dvRow.rfind("version-row-", 0) == 0);
    press(app, ui::RemoteKey::Enter, 32ms); // probe the chosen version
    app.step(kStart + 48ms, kReady);        // poll answers: the start decision refuses

    // Nothing was played raw: no Play reached the session. The producer and
    // plane are retired on refusal, never kept behind the refusal sheet.
    CHECK(player.startCalls == 0);
    CHECK(player.stopCalls == 1);
    CHECK_FALSE(player.active);
    CHECK(app.snapshot().playerOwnsSurface);
    CHECK(app.hud() == nullptr);
    CHECK(app.snapshot().state.state == "recovery");
    REQUIRE(app.recoverySheet() != nullptr);
    CHECK(app.recoveryReason() == player::TerminalReason::None);
    // Versions is a real focusable action here; Retry is not offered for a
    // refusal of this edition's Profile 7 enhancement layer.
    CHECK(element(app.snapshot(), "recovery-retry") == nullptr);
    REQUIRE(element(app.snapshot(), "recovery-versions") != nullptr);
    CHECK(element(app.snapshot(), "recovery-versions")->text == "Versions");
    REQUIRE(element(app.snapshot(), "recovery-back") != nullptr);
    CHECK(element(app.snapshot(), "recovery-back")->text == "Back");
    CHECK(app.snapshot().state.focusedElement ==
          std::string(ui::RecoverySheet::kVersionsId));
    REQUIRE(app.playbackNotice() != nullptr);
    CHECK(app.playbackNotice()->kind == platform::PlaybackNoticeKind::Refusal);
    CHECK(app.playbackNotice()->reasonCode == "dolby_vision_profile7_unverified");
    CHECK(app.playbackNotice()->text ==
          "Dolby Vision Profile 7 enhancement-layer playback is not verified on this TV");
    CHECK(app.playbackNotice()->recoveryActions ==
          std::vector<std::string>{"Versions", "Back"});
    const debugapi::Element* actions = element(app.snapshot(), "playback-notice-actions");
    REQUIRE(actions != nullptr);
    CHECK(actions->text.find("Versions") != std::string::npos);
    CHECK(actions->text.find("Back") != std::string::npos);

    // Back leaves the refusal and returns to Detail with version focus intact;
    // the already-retired attempt is not stopped a second time.
    press(app, ui::RemoteKey::Back, 64ms);
    CHECK(player.stopCalls == 1);
    CHECK(app.hud() == nullptr);
    CHECK(app.recoverySheet() == nullptr);
    REQUIRE(app.snapshot().state.route == "detail");
    CHECK(app.snapshot().state.focusedElement == dvRow);
    removeSources(list);
}

TEST_CASE("Dolby Vision Profile 7 refusal Versions action reaches the version list") {
    ScopedEnv flag(Application::kDolbyVisionP7RawFlag, nullptr);
    const auto list = sourcesWithOneMedia("dv-p7-versions-action");
    StubPlayer player;
    awaitStartDecision(player);
    player.probeFacts.streams = {dolbyVisionVideo(7, true),
                                 stream(1, player::StreamKind::Audio, "aac", "eng", 2)};
    Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
    press(app, ui::RemoteKey::Enter, 0ms); // Home -> Detail
    press(app, ui::RemoteKey::Down, 16ms); // version row
    press(app, ui::RemoteKey::Enter, 32ms);
    app.step(kStart + 48ms, kReady);
    REQUIRE(app.recoverySheet() != nullptr);
    REQUIRE(app.snapshot().state.focusedElement ==
            std::string(ui::RecoverySheet::kVersionsId));
    // Enter activates the focused Versions action, returning to the exact
    // source's version list without starting anything.
    press(app, ui::RemoteKey::Enter, 64ms);
    REQUIRE(app.snapshot().state.route == "detail");
    CHECK(app.snapshot().state.focusedElement.rfind("version-row-", 0) == 0);
    CHECK(app.recoverySheet() == nullptr);
    CHECK(player.startCalls == 0);
    CHECK(player.stopCalls == 1);
    removeSources(list);
}

TEST_CASE("Dolby Vision Profile 7 direct-source refusal offers honest Back only") {
    ScopedEnv flag(Application::kDolbyVisionP7RawFlag, nullptr);
    const auto list = sourcesWithOneMedia("dv-p7-direct");
    StubPlayer player;
    awaitStartDecision(player);
    player.probeFacts.streams = {dolbyVisionVideo(7, true),
                                 stream(1, player::StreamKind::Audio, "aac", "eng", 2)};
    auto shell = std::make_unique<ShellRuntime>(kStart, list.string());
    std::filesystem::path media = list;
    media.replace_extension(".mkv");
    // Admit a direct open of the saved source, then remove it from the store
    // before the frame runs: there is no saved/library version list to offer.
    REQUIRE(shell->openSavedSource(media.string()));
    std::string removeError;
    REQUIRE(shell->submit(ShellRuntime::CommandOp::RemoveSource, ui::RemoteKey::Enter,
                          media.string(), removeError) != 0);
    shell->step(kStart);
    Application app(std::move(shell), player.binding());
    app.step(kStart, kReady);
    app.step(kStart + 16ms, kReady);
    REQUIRE(app.recoverySheet() != nullptr);
    CHECK(element(app.snapshot(), "recovery-retry") == nullptr);
    CHECK(element(app.snapshot(), "recovery-versions") == nullptr);
    REQUIRE(element(app.snapshot(), "recovery-back") != nullptr);
    CHECK(app.snapshot().state.focusedElement == std::string(ui::RecoverySheet::kBackId));
    REQUIRE(app.playbackNotice() != nullptr);
    CHECK(app.playbackNotice()->recoveryActions == std::vector<std::string>{"Back"});
    const debugapi::Element* actions = element(app.snapshot(), "playback-notice-actions");
    REQUIRE(actions != nullptr);
    CHECK(actions->text == "Back");
    CHECK(actions->text.find("Versions") == std::string::npos);
    CHECK(player.startCalls == 0);
    CHECK(player.stopCalls == 1);
    press(app, ui::RemoteKey::Back, 32ms);
    CHECK(app.recoverySheet() == nullptr);
    CHECK(player.stopCalls == 1);
    removeSources(list);
}

TEST_CASE("Dolby Vision Profile 7 refusal also gates an already-opened attempt") {
    ScopedEnv flag(Application::kDolbyVisionP7RawFlag, nullptr);
    const auto list = sourcesWithOneMedia("dv-p7-opened");
    StubPlayer player;
    player.openState = PlayerBinding::OpenState::Opened; // no start-decision pause
    player.probeFacts.streams = {dolbyVisionVideo(7, true),
                                 stream(1, player::StreamKind::Audio, "aac", "eng", 2)};
    Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
    openSources(app);
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Enter, {}}).accepted);
    app.step(kStart, kReady);
    CHECK(player.startCalls == 0);
    CHECK(player.stopCalls == 1);
    CHECK(app.hud() == nullptr);
    REQUIRE(app.recoverySheet() != nullptr);
    CHECK(app.snapshot().state.state == "recovery");
    removeSources(list);
}

TEST_CASE("HDR10 and Dolby Vision profile 8 streams still start normally") {
    {
        ScopedEnv flag(Application::kDolbyVisionP7RawFlag, nullptr);
        const auto list = sourcesWithOneMedia("hdr10-start");
        StubPlayer player;
        awaitStartDecision(player);
        player::StreamInfo video = stream(0, player::StreamKind::Video, "hevc");
        video.colorTransfer = 16; // PQ / HDR10, no Dolby Vision record
        player.probeFacts.streams = {video,
                                     stream(1, player::StreamKind::Audio, "aac", "eng", 2)};
        Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
        probeAttempt(app, player);
        CHECK(player.startCalls == 1);
        CHECK(app.hud() != nullptr);
        CHECK(app.playbackNotice() == nullptr);
        removeSources(list);
    }
    {
        ScopedEnv flag(Application::kDolbyVisionP7RawFlag, nullptr);
        const auto list = sourcesWithOneMedia("dv8-start");
        StubPlayer player;
        awaitStartDecision(player);
        player.probeFacts.streams = {dolbyVisionVideo(8, false),
                                     stream(1, player::StreamKind::Audio, "aac", "eng", 2)};
        Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
        probeAttempt(app, player);
        CHECK(player.startCalls == 1);
        CHECK(app.hud() != nullptr);
        CHECK(app.playbackNotice() == nullptr);
        removeSources(list);
    }
}

TEST_CASE("the developer flag keeps the Dolby Vision Profile 7 raw route reachable and records it") {
    ScopedEnv flag(Application::kDolbyVisionP7RawFlag, "1");
    const auto list = sourcesWithOneMedia("dv-p7-dev");
    StubPlayer player;
    awaitStartDecision(player);
    player.probeFacts.streams = {dolbyVisionVideo(7, true),
                                 stream(1, player::StreamKind::Audio, "aac", "eng", 2)};
    Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
    probeAttempt(app, player);

    // The original route is still reachable with the explicit flag on.
    CHECK(player.startCalls == 1);
    CHECK(app.hud() != nullptr);
    CHECK(app.playbackNotice() == nullptr);
    const json evidence = playerJson(app);
    CHECK(evidence["video"]["dolbyVisionProfile7Raw"] == true);
    CHECK(evidence["video"]["dolbyVisionProfile7RawFlag"] == "SILO_DV_P7_RAW");
    removeSources(list);
}


// ---- P0-9: subtitle options in the Subtitles pane ----

TEST_CASE("subtitle options overlay changes delay, resets overrides, and persists only confirmed") {
    const auto list = sourcesWithOneMedia("subtitle-options");
    const std::string mediaId = "file:/media/film.mkv:1:2";
    const std::string sourceId = sourceIdForList(list);
    StubPlayer player;
    awaitStartDecision(player);
    player.probeFacts.streams = trackedStreams();
    player.probeFacts.stableTrackIds = {"id-eng", "id-fra", "id-sub"};
    player.probeFacts.resourceIdentity = mediaId;
    player.subtitleStyleSupported = true;
    player.subtitleStyleReason.clear();
    Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
    std::vector<media::TrackPreference> saved;
    app.setPreferenceSink([&](const media::TrackPreference& p) { saved.push_back(p); });
    probeAttempt(app, player);
    REQUIRE(app.hud() != nullptr);

    // Select the file's subtitle stream: the chooser opens Off at row 0, the
    // track at row 1, and the Subtitles options row after it at row 2.
    for (int i = 0; i < 3; ++i) {
        REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Right, {}}).accepted);
        app.step(kStart + 16ms, kReady);
    }
    REQUIRE(app.hud()->focusedId() == "player-hud-subtitles");
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Enter, {}}).accepted);
    app.step(kStart + 32ms, kReady);
    REQUIRE(app.snapshot().state.ui.hudMenu == "subtitles");
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Down, {}}).accepted);
    app.step(kStart + 48ms, kReady);
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Enter, {}}).accepted);
    app.step(kStart + 64ms, kReady);
    REQUIRE(player.subtitlePicks == std::vector<int>{3});
    app.step(kStart + 80ms, kReady);
    REQUIRE(saved.size() == 1); // the proven track choice itself
    saved.clear();

    // Reopen the Subtitles pane, move to Subtitles options and open it.
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Enter, {}}).accepted);
    app.step(kStart + 96ms, kReady);
    REQUIRE(app.snapshot().state.ui.hudMenu == "subtitles");
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Down, {}}).accepted);
    app.step(kStart + 112ms, kReady);
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Enter, {}}).accepted);
    app.step(kStart + 128ms, kReady);
    REQUIRE(app.hud()->subtitleOptions() != nullptr);
    REQUIRE(app.hud()->subtitleOptions()->focusedId() == "subtitle-delay");

    // Right raises Delay by 100 ms and the confirmed value is remembered with
    // the active track, never replacing the track with another.
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Right, {}}).accepted);
    app.step(kStart + 144ms, kReady);
    CHECK(player.subtitleControls.delayMs == 100);
    REQUIRE(saved.size() == 1);
    CHECK(saved[0].kind == media::TrackKind::Subtitle);
    CHECK(saved[0].mediaId == mediaId);
    CHECK(saved[0].sourceId == sourceId);
    CHECK(saved[0].subtitleDelayMs == 100);
    CHECK(saved[0].subtitleSizeIndex == 1);
    CHECK(saved[0].stableTrackId == "id-sub");
    CHECK(player.subtitlePicks == std::vector<int>{3});

    // Reset clears every override while the selected track stays applied.
    for (int i = 0; i < 4; ++i) {
        REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Down, {}}).accepted);
        app.step(kStart + 160ms + std::chrono::milliseconds(i * 16), kReady);
    }
    REQUIRE(app.hud()->subtitleOptions()->focusedId() == "subtitle-reset");
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Enter, {}}).accepted);
    app.step(kStart + 240ms, kReady);
    CHECK(player.subtitleControls == player::SubtitleControls{});
    REQUIRE(saved.size() == 2);
    CHECK(saved.back().subtitleDelayMs == 0);
    CHECK(saved.back().stableTrackId == "id-sub");
    CHECK(player.subtitlePicks == std::vector<int>{3});
    CHECK(player.subtitleSelection.applied == 3);

    // A refused override is reported and never written or kept as the value.
    player.refuseSubtitleControls = true;
    saved.clear();
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Up, {}}).accepted); // Background
    app.step(kStart + 256ms, kReady);
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Up, {}}).accepted); // Offset
    app.step(kStart + 272ms, kReady);
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Up, {}}).accepted); // Size
    app.step(kStart + 288ms, kReady);
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Up, {}}).accepted); // Delay
    app.step(kStart + 304ms, kReady);
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Right, {}}).accepted);
    app.step(kStart + 320ms, kReady);
    CHECK(saved.empty());
    CHECK(player.subtitleControls == player::SubtitleControls{});
    REQUIRE(app.playbackNotice() != nullptr);
    CHECK(app.playbackNotice()->reasonCode == "subtitle_refused");
    CHECK(app.playbackNotice()->text.find("refused") != std::string::npos);
    removeSources(list);
}

TEST_CASE("subtitle options rows are disabled with the renderer's visible reason") {
    const auto list = sourcesWithOneMedia("subtitle-options-disabled");
    const std::string mediaId = "file:/media/film.mkv:1:2";
    StubPlayer player;
    awaitStartDecision(player);
    player.probeFacts.streams = trackedStreams();
    player.probeFacts.resourceIdentity = mediaId;
    player.subtitleStyleSupported = false;
    player.subtitleStyleReason = "Bitmap subtitles have authored pixels";
    Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
    probeAttempt(app, player);
    REQUIRE(app.hud() != nullptr);
    for (int i = 0; i < 3; ++i) {
        REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Right, {}}).accepted);
        app.step(kStart + 16ms, kReady);
    }
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Enter, {}}).accepted);
    app.step(kStart + 32ms, kReady);
    REQUIRE(app.snapshot().state.ui.hudMenu == "subtitles");
    // No track active: opens Off row 0; Down skips the track to options row 2.
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Down, {}}).accepted);
    app.step(kStart + 48ms, kReady);
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Down, {}}).accepted);
    app.step(kStart + 64ms, kReady);
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Enter, {}}).accepted);
    app.step(kStart + 80ms, kReady);
    REQUIRE(app.hud()->subtitleOptions() != nullptr);
    const platform::AppSnapshot& snap = app.snapshot();
    const auto text = [&](const char* id) -> std::string {
        const std::string* value = elementText(snap, id);
        return value ? *value : std::string();
    };
    CHECK(text("subtitle-delay") == "Delay: 0 ms");
    CHECK(text("subtitle-size").find("Bitmap subtitles have authored pixels") !=
          std::string::npos);
    CHECK(text("subtitle-offset").find("Bitmap subtitles have authored pixels") !=
          std::string::npos);
    CHECK(text("subtitle-background").find("Bitmap subtitles have authored pixels") !=
          std::string::npos);
    // Down skips all disabled style rows straight to Reset.
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Down, {}}).accepted);
    app.step(kStart + 96ms, kReady);
    CHECK(app.hud()->subtitleOptions()->focusedId() == "subtitle-reset");
    removeSources(list);
}

TEST_CASE("saved subtitle controls are restored with the remembered track") {
    const auto list = sourcesWithOneMedia("subtitle-controls-restore");
    const std::string mediaId = "file:/media/film.mkv:1:2";
    const std::string sourceId = sourceIdForList(list);
    auto library = std::make_shared<media::LibraryStore>();
    media::TrackPreference savedPref;
    savedPref.profileScope = media::kLocalProfileScope;
    savedPref.mediaId = mediaId;
    savedPref.sourceId = sourceId;
    savedPref.identityStrength = media::IdentityStrength::Verified;
    savedPref.kind = media::TrackKind::Subtitle;
    savedPref.stableTrackId = "id-sub";
    savedPref.language = "eng";
    savedPref.codec = "ass";
    savedPref.selectionRevision = 4;
    savedPref.subtitleDelayMs = 300;
    savedPref.subtitleSizeIndex = 3;
    savedPref.subtitleOffset = 2;
    savedPref.subtitleBackground = 0;
    REQUIRE(library->recordPreference(savedPref));

    StubPlayer player;
    awaitStartDecision(player);
    player.probeFacts.streams = trackedStreams();
    player.probeFacts.stableTrackIds = {"id-eng", "id-fra", "id-sub"};
    player.probeFacts.resourceIdentity = mediaId;
    player.subtitleStyleSupported = true;
    player.subtitleStyleReason.clear();
    Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
    app.setLibrary(library);
    probeAttempt(app, player);
    REQUIRE(player.subtitlePicks == std::vector<int>{3});
    CHECK(player.subtitleControls.delayMs == 300);
    CHECK(player.subtitleControls.sizePx() == 65);
    CHECK(player.subtitleControls.offset == player::SubtitleOffset::Top);
    CHECK(player.subtitleControls.background == player::SubtitleBackground::Box);
    removeSources(list);
}

// ---- H4: typed refill hold and terminal recovery ----

TEST_CASE("refill timeout shows an interactive recovery sheet and Retry resumes same source") {
    const auto list = sourcesWithOneMedia("refill-recovery");
    StubPlayer player;
    awaitStartDecision(player);
    player.probeFacts.resourceIdentity = "file:/tmp/refill-recovery-identity";
    player.resumeData.identity = player.probeFacts.resourceIdentity;
    Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
    probeAttempt(app, player);
    REQUIRE(app.hud() != nullptr);
    REQUIRE(player.opens == 1);
    const std::string sourceUri = player.openedUris.back();

    // Normal involuntary buffering stays passive informational UI.
    player.holdReason = player::HoldReason::Refilling;
    app.step(kStart + 32ms, kReady);
    CHECK(app.hud() != nullptr);
    CHECK(app.recoverySheet() == nullptr);
    CHECK(app.playbackNotice() == nullptr);
    CHECK(app.snapshot().state.state == "player");

    // At the monotonic deadline the attempt ends with the typed reason.
    player.holdReason = player::HoldReason::None;
    player.terminalReason = player::TerminalReason::RefillTimeout;
    player.terminalErrorText = "buffering timed out: video cushion was not refilled";
    player.verifiedPosition = 41'000'000'000LL;
    player.active = false;
    app.step(kStart + 48ms, kReady);

    REQUIRE(app.recoverySheet() != nullptr);
    CHECK(app.recoveryReason() == player::TerminalReason::RefillTimeout);
    CHECK(app.hud() == nullptr);
    CHECK(app.snapshot().state.route == "player");
    CHECK(app.snapshot().state.state == "recovery");
    CHECK(app.snapshot().state.ui.hudMenu == "recovery");
    CHECK(app.snapshot().state.focusedElement == std::string(ui::RecoverySheet::kRetryId));
    REQUIRE(app.playbackNotice() != nullptr);
    CHECK(app.playbackNotice()->kind == platform::PlaybackNoticeKind::Persistent);
    CHECK(app.playbackNotice()->reasonCode == "REFILL_TIMEOUT");
    CHECK(app.playbackNotice()->recoveryActions ==
          std::vector<std::string>{"Retry", "Versions", "Back"});

    const debugapi::Element* retry = element(app.snapshot(), "recovery-retry");
    const debugapi::Element* versions = element(app.snapshot(), "recovery-versions");
    const debugapi::Element* back = element(app.snapshot(), "recovery-back");
    REQUIRE(retry != nullptr);
    REQUIRE(versions != nullptr);
    REQUIRE(back != nullptr);
    CHECK(retry->text == "Retry");
    CHECK(versions->text == "Versions");
    CHECK(back->text == "Back");
    CHECK(retry->type == "button");
    CHECK(versions->type == "button");
    CHECK(back->type == "button");
    const debugapi::Element* noticeReason = element(app.snapshot(), "playback-notice-reason");
    REQUIRE(noticeReason != nullptr);
    CHECK(noticeReason->text == "REFILL_TIMEOUT");

    const json playerState = playerJson(app);
    CHECK(playerState["session"]["terminalReason"] == "REFILL_TIMEOUT");
    CHECK(playerState["notice"]["reasonCode"] == "REFILL_TIMEOUT");
    CHECK(playerState["notice"]["recoveryActions"] ==
          json::array({"Retry", "Versions", "Back"}));

    // Retry opens a fresh attempt for the exact same source at the last
    // verified position; it does not substitute another URI. The binding's
    // fresh open replaces the previous attempt's retained typed facts.
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Enter, {}}).accepted);
    app.step(kStart + 64ms, kReady);
    app.step(kStart + 80ms, kReady);
    CHECK(player.opens == 2);
    REQUIRE(player.openedUris.size() == 2);
    CHECK(player.openedUris.back() == sourceUri);
    CHECK(player.startCalls == 2);
    CHECK(player.startPositionNs == 41'000'000'000LL);
    CHECK(app.recoverySheet() == nullptr);
    CHECK(app.playbackNotice() == nullptr);
    REQUIRE(app.hud() != nullptr);
    CHECK(app.snapshot().state.state == "player");
    removeSources(list);
}

TEST_CASE("refill recovery Back and Versions restore the prior screen and focus") {
    SUBCASE("remote Back takes the same route as the sheet Back action") {
        const auto list = sourcesWithOneMedia("refill-back");
        StubPlayer player;
        Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
        openAttempt(app, player);
        player.terminalReason = player::TerminalReason::RefillTimeout;
        player.active = false;
        app.step(kStart + 16ms, kReady);
        REQUIRE(app.recoverySheet() != nullptr);
        REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Back, {}}).accepted);
        app.step(kStart + 32ms, kReady);
        CHECK(app.recoverySheet() == nullptr);
        CHECK(app.playbackNotice() == nullptr);
        CHECK(app.snapshot().state.route == "sources");
        CHECK(app.snapshot().state.focusedElement == "source-0");
        CHECK_FALSE(app.snapshot().playerOwnsSurface);
        removeSources(list);
    }
    SUBCASE("the sheet Back button restores the same focus") {
        const auto list = sourcesWithOneMedia("refill-back-button");
        StubPlayer player;
        Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
        openAttempt(app, player);
        player.terminalReason = player::TerminalReason::RefillTimeout;
        player.active = false;
        app.step(kStart + 16ms, kReady);
        REQUIRE(app.recoverySheet() != nullptr);
        REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Down, {}}).accepted);
        app.step(kStart + 32ms, kReady);
        REQUIRE(app.snapshot().state.focusedElement ==
                std::string(ui::RecoverySheet::kVersionsId));
        REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Down, {}}).accepted);
        app.step(kStart + 48ms, kReady);
        REQUIRE(app.snapshot().state.focusedElement == std::string(ui::RecoverySheet::kBackId));
        REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Enter, {}}).accepted);
        app.step(kStart + 64ms, kReady);
        CHECK(app.snapshot().state.route == "sources");
        CHECK(app.snapshot().state.focusedElement == "source-0");
        removeSources(list);
    }
    SUBCASE("Versions returns to the Detail version list for the exact source") {
        const auto list = sourcesWithOneMedia("refill-versions");
        StubPlayer player;
        Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
        openAttempt(app, player);
        player.terminalReason = player::TerminalReason::RefillTimeout;
        player.active = false;
        app.step(kStart + 16ms, kReady);
        REQUIRE(app.recoverySheet() != nullptr);
        REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Down, {}}).accepted);
        app.step(kStart + 32ms, kReady);
        REQUIRE(app.snapshot().state.focusedElement ==
                std::string(ui::RecoverySheet::kVersionsId));
        REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Enter, {}}).accepted);
        app.step(kStart + 48ms, kReady);
        CHECK(app.snapshot().state.route == "detail");
        CHECK(app.snapshot().state.focusedElement.rfind("version-row-", 0) == 0);
        CHECK(app.recoverySheet() == nullptr);
        removeSources(list);
    }
}


// ---- H1/H2/M1 regression coverage ----

TEST_CASE("h1 home queued scroll then OK never opens the not-yet-presented card") {
    const auto list = sourcesWithTwoMedia("h1-scroll");
    StubPlayer player;
    Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
    REQUIRE(app.snapshot().state.route == "home");
    REQUIRE(app.snapshot().state.focusedElement == "home-ra-0");
    // One input batch: Right scrolls to card 1, then Enter was queued against
    // the presented card 0. It must be discarded, not retargeted to card 1.
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Right, {}}).accepted);
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Enter, {}}).accepted);
    app.step(kStart, kReady);
    CHECK(app.snapshot().state.route == "home");
    CHECK(app.snapshot().state.focusedElement == "home-ra-1");
    removeTwoMedia(list);
}

TEST_CASE("h1 home reorder under a queued OK chooses the stable card or nothing, never the replacement") {
    const auto list = sourcesWithTwoMedia("h1-home-reorder");
    std::filesystem::path pathA = list;
    pathA.replace_extension("-a.mkv");
    std::filesystem::path pathB = list;
    pathB.replace_extension("-b.mkv");
    auto library = std::make_shared<media::LibraryStore>();
    auto buildLibrary = [&](bool aNewest) {
        auto store = std::make_shared<media::LibraryStore>();
        const int64_t aAt = aNewest ? 9000 : 1000;
        const int64_t bAt = aNewest ? 1000 : 9000;
        store->recordProgress("id-a", "Alpha", media::redactUri(pathA.string()),
                              media::IdentityStrength::Verified, 60'000'000'000LL,
                              600'000'000'000LL, aAt, media::sourceIdFor(pathA.string()));
        store->recordProgress("id-b", "Beta", media::redactUri(pathB.string()),
                              media::IdentityStrength::Verified, 60'000'000'000LL,
                              600'000'000'000LL, bAt, media::sourceIdFor(pathB.string()));
        return store;
    };
    library = buildLibrary(true); // Alpha first
    StubPlayer player;
    Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
    app.setLibrary(library);
    REQUIRE(app.snapshot().state.focusedElement == "home-cw-0");
    CHECK(element(app.snapshot(), "home-cw-0")->text == "Alpha");
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Enter, {}}).accepted);
    // Reorder the rail before the queued Enter is applied.
    app.setLibrary(buildLibrary(false)); // Beta first, Alpha still focused by stable id
    app.step(kStart, kReady);
    if (app.snapshot().state.route == "detail") {
        const debugapi::Element* title = element(app.snapshot(), "detail-title");
        REQUIRE(title != nullptr);
        CHECK(title->text == "Alpha");
    } else {
        CHECK(app.snapshot().state.route == "home");
    }
    removeTwoMedia(list);
}

TEST_CASE("h1 two queued OKs cannot activate a newly opened Subtitles menu") {
    const auto list = sourcesWithOneMedia("h1-subtitles");
    StubPlayer player;
    awaitStartDecision(player);
    player.probeFacts.streams = trackedStreams();
    Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
    probeAttempt(app, player);
    app.step(kStart + 32ms, kReady);
    REQUIRE(app.hud() != nullptr);
    for (int i = 0; i < 8 && app.hud()->focusedId() != "player-hud-subtitles"; ++i) {
        REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Right, {}}).accepted);
        app.step(kStart + 48ms + std::chrono::milliseconds(16 * i), kReady);
    }
    REQUIRE(app.hud()->focusedId() == "player-hud-subtitles");
    // Two OKs admitted against the same presented control: the first opens
    // Subtitles, the second must not select its first row before it is drawn.
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Enter, {}}).accepted);
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Enter, {}}).accepted);
    app.step(kStart + 300ms, kReady);
    REQUIRE(app.hud() != nullptr);
    CHECK(app.hud()->trackMenu() != nullptr);
    CHECK(player.subtitlePicks.empty());
    CHECK(player.subtitlesOffPicks == 0);
    // After the new layer has been presented, navigation and one OK reach a
    // choosable subtitle row.
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Down, {}}).accepted);
    app.step(kStart + 316ms, kReady);
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Enter, {}}).accepted);
    app.step(kStart + 332ms, kReady);
    CHECK(player.subtitlePicks == std::vector<int>{3});
    removeSources(list);
}

TEST_CASE("h2 recovery Retry refuses replaced bytes at the same URL and stays in recovery") {
    const auto list = sourcesWithOneMedia("h2-retry-mismatch");
    StubPlayer player;
    awaitStartDecision(player);
    player.probeFacts.resourceIdentity = "identity-A";
    Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
    probeAttempt(app, player);
    REQUIRE(player.startCalls == 1);
    CHECK(player.startPositionNs == 0);

    // The playing A fails involuntarily; history/position is retained.
    player.terminalReason = player::TerminalReason::RefillTimeout;
    player.active = false;
    player.verifiedPosition = 30'000'000'000LL;
    app.step(kStart + 32ms, kReady);
    REQUIRE(app.recoverySheet() != nullptr);

    // The same URL now serves different bytes (B). The fresh attempt's probe
    // proves B, so Retry must not start it and must not fall through to zero.
    player.probeFacts.resourceIdentity = "identity-B";
    REQUIRE(app.submit({AppCommand::Kind::Key, ui::RemoteKey::Enter, {}}).accepted);
    app.step(kStart + 48ms, kReady); // Retry opens a fresh attempt
    app.step(kStart + 64ms, kReady); // probe answers: identity mismatch
    CHECK(player.opens == 2);
    CHECK(player.startCalls == 1); // never started B
    REQUIRE(app.recoverySheet() != nullptr);
    CHECK(ui::findElement(app.recoverySheet()->root(), ui::RecoverySheet::kRetryId) == nullptr);
    REQUIRE(ui::findElement(app.recoverySheet()->root(), ui::RecoverySheet::kVersionsId) != nullptr);
    REQUIRE(ui::findElement(app.recoverySheet()->root(), ui::RecoverySheet::kBackId) != nullptr);
    removeSources(list);
}

TEST_CASE("m1 Detail Start Over with history starts at zero once without double-confirm") {
    const auto list = sourcesWithOneMedia("m1-start-over");
    std::filesystem::path mediaFile = list;
    const std::string mediaPath = mediaFile.replace_extension(".mkv").string();
    const std::string identity = media::mediaIdentity(mediaPath);
    REQUIRE_FALSE(identity.empty());
    constexpr std::int64_t kStoredNs = 41LL * 60 * 1'000'000'000;
    auto library = std::make_shared<media::LibraryStore>();
    library->recordProgress(identity, "Film", media::redactUri(mediaPath),
                            media::IdentityStrength::Verified, kStoredNs,
                            100LL * 60 * 1'000'000'000, 5000);
    StubPlayer player;
    awaitStartDecision(player);
    player.resumeData.identity = identity;
    player.resumeData.positionNs = kStoredNs;
    player.probeFacts.resourceIdentity = identity;
    Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
    app.setLibrary(library);
    REQUIRE(app.snapshot().state.focusedElement == "home-cw-0");
    press(app, ui::RemoteKey::Enter, 0ms + 0ms); // Home -> Detail
    REQUIRE(app.snapshot().state.route == "detail");
    REQUIRE(element(app.snapshot(), "detail-start-over") != nullptr);
    press(app, ui::RemoteKey::Right, 16ms);
    REQUIRE(app.snapshot().state.focusedElement == "detail-start-over");
    press(app, ui::RemoteKey::Enter, 32ms); // explicit Start Over
    app.step(kStart + 48ms, kReady);        // probe answers and starts
    CHECK(app.resumePrompt() == nullptr);
    CHECK(player.startCalls == 1);
    CHECK(player.startPositionNs == 0);
    REQUIRE(app.snapshot().state.resume.decision.has_value());
    CHECK(*app.snapshot().state.resume.decision == "startOver");
    // No preemptive clearing of the saved history.
    REQUIRE(library->find(identity) != nullptr);
    CHECK(library->find(identity)->positionNs == kStoredNs);
    removeSources(list);
}

TEST_CASE("debug projection disabled skips full player/evidence JSON every frame") {
    const auto list = sourcesWithOneMedia("projection-off");
    StubPlayer player;
    player.evidence = "{\"expensive\":\"full-evidence\"}";
    Application app(std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
    app.setStateProjectionEnabled(false);
    player.evidenceFetches = 0; // constructor's initial snapshot is outside the frame loop
    openAttempt(app, player);
    CHECK(player.evidenceFetches == 0);
    CHECK(app.snapshot().state.player == "{}");
    CHECK(app.snapshot().state.route == "player");
    CHECK(app.snapshot().playerOwnsSurface);
    removeSources(list);
}

TEST_CASE("TheIntroDB external markers drive Skip Intro/Recap and Credits fallback") {
    constexpr std::int64_t kSec = 1'000'000'000LL;
    const std::int64_t dur = 2700 * kSec; // 45 min episode
    const std::vector<ether::SkipMarker> markers{
        {"recap", 0.0, 35.0},
        {"intro", 90.0, 175.0},
        {"credits", 2460.0, 2680.0},
    };

    // Recap active at 10 s, hides 2 s before end (34 s).
    const auto recap = Application::detectSkipSegment(nullptr, 10 * kSec, dur, &markers);
    REQUIRE(recap.has_value());
    CHECK(recap->kind == Application::SkipSegmentKind::Recap);
    CHECK(recap->targetChapterIndex == -1);
    CHECK(recap->endNs == 35 * kSec);
    CHECK_FALSE(Application::detectSkipSegment(nullptr, 34 * kSec, dur, &markers).has_value());

    // Intro active at 110 s, skips to 175 s.
    const auto intro = Application::detectSkipSegment(nullptr, 110 * kSec, dur, &markers);
    REQUIRE(intro.has_value());
    CHECK(intro->kind == Application::SkipSegmentKind::Intro);
    CHECK(intro->startNs == 90 * kSec);
    CHECK(intro->endNs == 175 * kSec);

    // Credits external marker drives effectiveEndPositionNs when chapters are absent.
    const auto endNs = Application::effectiveEndPositionNs(nullptr, dur, &markers);
    REQUIRE(endNs.has_value());
    CHECK(*endNs == 2460 * kSec);

    // Real MKV chapters take precedence over external markers when present.
    const std::vector<player::Chapter> chapterList{
        {0, 80 * kSec, "Cold Open"},
        {80 * kSec, 165 * kSec, "Opening Credits"},
        {165 * kSec, 2420 * kSec, "Act 1"},
        {2420 * kSec, dur, "End Credits"},
    };
    const player::ChapterNavigation chapters(chapterList, dur);
    const auto fromChapter = Application::detectSkipSegment(&chapters, 100 * kSec, dur, &markers);
    REQUIRE(fromChapter.has_value());
    CHECK(fromChapter->chapterIndex == 1);
    CHECK(fromChapter->targetChapterIndex == 2);
    CHECK(fromChapter->endNs == 165 * kSec);
    const auto endFromChapter = Application::effectiveEndPositionNs(&chapters, dur, &markers);
    REQUIRE(endFromChapter.has_value());
    CHECK(*endFromChapter == 2420 * kSec);
}

TEST_CASE("Decoration::Logo renders aspect-fit left-aligned image and falls back to text while loading") {
    ui::Element root;
    root.id = "logo-test-root";
    root.style.flow = ui::Flow::Column;
    root.style.padding = ui::Insets{88, 120, 0, 0};

    ui::Element title;
    title.type = ui::ElementType::Label;
    title.id = "logo-title";
    title.text = "Wildwood";
    title.style.decoration = ui::Decoration::Logo;
    title.style.artwork = "/api/v2/images/wildwood-logo";
    title.style.width = ui::AxisSize{860};
    title.style.height = ui::AxisSize{100};
    root.children.push_back(std::move(title));
    ui::solveLayout(root, ui::LayoutConstraints{1920, 1080});

    // While logo image is still loading, text fallback paints (no Image rect).
    ui::FramePainter painter;
    ui::PaintContext loadingCtx;
    loadingCtx.artwork = [](std::string_view, bool) -> std::shared_ptr<const ui::Image> {
        return nullptr;
    };
    painter.beginFrame();
    painter.append(root, loadingCtx);
    const ui::UiFrame loadingFrame = painter.finish();
    bool hasImageWhenLoading = false;
    for (const ui::PaintRect& r : loadingFrame.rectangles)
        if (r.decoration == ui::Decoration::Image) hasImageWhenLoading = true;
    CHECK_FALSE(hasImageWhenLoading);
    CHECK_FALSE(loadingFrame.rectangles.empty()); // bitmap text fallback drew

    // Once a 400x100 logo arrives, emits aspect-fit left-aligned Image rect (400x100)
    // with radius 0 and suppresses fallback text.
    auto logoImg = std::make_shared<ui::Image>();
    logoImg->width = 400;
    logoImg->height = 100;
    logoImg->rgba.assign(400 * 100 * 4, 255);
    ui::PaintContext readyCtx;
    readyCtx.artwork = [&](std::string_view, bool) { return logoImg; };
    painter.beginFrame();
    painter.append(root, readyCtx);
    const ui::UiFrame readyFrame = painter.finish();
    REQUIRE(readyFrame.rectangles.size() == 1);
    const ui::PaintRect& imgRect = readyFrame.rectangles.front();
    CHECK(imgRect.decoration == ui::Decoration::Image);
    CHECK(imgRect.radius == 0);
    CHECK(imgRect.rect.x == 88);
    CHECK(imgRect.rect.y == 120);
    CHECK(imgRect.rect.w == 400);
    CHECK(imgRect.rect.h == 100);
    CHECK(imgRect.image == logoImg);
}
