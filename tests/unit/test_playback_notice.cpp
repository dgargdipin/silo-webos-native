#include <doctest.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "media/library_store.hpp"
#include "media/sources_model.hpp"
#include "platform/application.hpp"
#include "platform/diagnostics.hpp"
#include "platform/shell_runtime.hpp"

// The playback notice on the screen the viewer is looking at: owned by
// Application, painted by the player overlay, written to the player JSON and
// recorded once per notice with a stable reason code.

using namespace std::chrono_literals;
using nlohmann::json;
using platform::AppCommand;
using platform::Application;
using platform::PlayerBinding;
using platform::ShellRuntime;
using platform::WindowState;

namespace {

constexpr ui::FrameTime kStart{};
const WindowState kReady{true, "win-7"};

ui::FrameTime frameAt(std::int64_t ms) {
    return ui::FrameTime{} + std::chrono::milliseconds(ms);
}

std::filesystem::path sourcesWithOneMedia(const std::string& name) {
    namespace fs = std::filesystem;
    const fs::path media = fs::temp_directory_path() / ("silo-notice-" + name + ".mkv");
    std::ofstream(media) << "x";
    const fs::path list = fs::temp_directory_path() / ("silo-notice-" + name + ".json");
    media::SourcesModel model;
    std::string error;
    REQUIRE_MESSAGE(model.add(media.string(), error), error);
    REQUIRE(model.save(list.string()).status == media::StoreStatus::Ok);
    return list;
}

void removeSources(const std::filesystem::path& list) {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::remove(fs::path(list).replace_extension(".mkv"), ec);
    fs::remove(list, ec);
}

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

std::vector<player::StreamInfo> trackedStreams() {
    return {stream(2, player::StreamKind::Audio, "aac", "eng", 6),
            stream(3, player::StreamKind::Audio, "ac3", "fra", 2),
            stream(4, player::StreamKind::Subtitle, "ass", "eng")};
}

struct StubPlayer {
    PlayerBinding::OpenState openState = PlayerBinding::OpenState::Probing;
    PlayerBinding::OpenState pollState = PlayerBinding::OpenState::AwaitingStartDecision;
    bool active = true;
    bool paused = false;
    bool playingObserved = true;
    int stopCalls = 0;
    std::string evidence = "{}";
    platform::ProbeFacts probeFacts;
    platform::ResumeFacts resumeData;
    player::AudioSelectionResult audioSelection;
    player::SelectionResult subtitleSelection;
    std::string refusalReason;
    // Scripted session behaviour that admitted a request without proving it.
    bool admitUnprovenAudio = false;
    bool admitUnprovenSubtitle = false;
    std::vector<int> audioPicks;
    std::vector<int> subtitlePicks;

    StubPlayer() {
        probeFacts.identityStrength = media::IdentityStrength::Verified;
        resumeData.identityStrength = media::IdentityStrength::Verified;
        probeFacts.streams = trackedStreams();
        audioSelection.activeIndex = 2;
    }

    PlayerBinding binding() {
        PlayerBinding b;
        b.open = [this](const std::string&, const std::string&, std::string& error) {
            // A fresh session starts with no selection facts of its own.
            audioSelection = player::AudioSelectionResult{};
            audioSelection.activeIndex = 2;
            subtitleSelection = player::SelectionResult{};
            refusalReason.clear();
            if (openState == PlayerBinding::OpenState::Failed) error = "probe refused";
            return openState;
        };
        b.poll = [this](std::string&) { return pollState; };
        b.probe = [this] { return probeFacts; };
        b.start = [](std::int64_t, int, std::string&) { return true; };
        b.awaitingStart = [] { return false; };
        b.pause = [this](std::string&) {
            paused = true;
            return true;
        };
        b.resume = [this](std::string&) {
            paused = false;
            return true;
        };
        b.stop = [this](const std::string&, std::string&) {
            ++stopCalls;
            active = false;
            return true;
        };
        b.stopping = [] { return false; };
        b.seekTo = [](std::int64_t, std::string&) { return true; };
        b.seekChapter = [](int, std::string&) { return true; };
        b.resumeFacts = [this](const std::string&) { return resumeData; };
        b.active = [this] { return active; };
        b.playingObserved = [this] { return playingObserved; };
        b.hudModel = [this] {
            ui::PlayerHudModel model;
            model.title = "Film";
            model.paused = paused;
            model.positionNs = 60'000'000'000LL;
            model.durationNs = 600'000'000'000LL;
            return model;
        };
        b.evidence = [this] { return evidence; };
        b.audioSelection = [this] { return audioSelection; };
        b.subtitleSelection = [this] { return subtitleSelection; };
        b.selectAudio = [this](int streamIndex, std::string& error) {
            audioPicks.push_back(streamIndex);
            audioSelection.requestedIndex = streamIndex;
            if (!refusalReason.empty()) {
                error = refusalReason;
                audioSelection.state = player::AudioSelectionState::Refused;
                audioSelection.reason = refusalReason;
                return false;
            }
            audioSelection.revision += 1;
            if (admitUnprovenAudio) {
                audioSelection.state = player::AudioSelectionState::Pending;
                return true;
            }
            audioSelection.state = player::AudioSelectionState::Applied;
            audioSelection.activeIndex = streamIndex;
            audioSelection.reason.clear();
            return true;
        };
        b.selectSubtitle = [this](int streamIndex, std::string& error) {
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
            subtitleSelection.requested = -1;
            subtitleSelection.applied = -1;
            subtitleSelection.appliedKnown = true;
            subtitleSelection.revision += 1;
            return true;
        };
        return b;
    }
};

const debugapi::Element* findNoticeElement(const Application& app, const std::string& id) {
    for (const debugapi::Element& e : app.snapshot().state.elements)
        if (e.id == id) return &e;
    return nullptr;
}

json playerJson(const Application& app) {
    return json::parse(app.snapshot().state.player);
}

struct Scene {
    StubPlayer player;
    std::filesystem::path list;
    std::unique_ptr<Application> app;
    std::int64_t nowMs = 0;

    explicit Scene(const char* name) {
        list = sourcesWithOneMedia(name);
        app = std::make_unique<Application>(
            std::make_unique<ShellRuntime>(kStart, list.string()), player.binding());
    }
    ~Scene() { removeSources(list); }

    void frame() { app->step(frameAt(nowMs), kReady); }
    void press(ui::RemoteKey key) {
        REQUIRE(app->submit({AppCommand::Kind::Key, key, {}}).accepted);
        nowMs += 16;
        frame();
    }
    void advance(std::int64_t ms) {
        nowMs += ms;
        frame();
    }
    void openAndPlay() {
        press(ui::RemoteKey::Up);    // Home content -> top bar
        press(ui::RemoteKey::Right); // Home tab -> Sources tab
        press(ui::RemoteKey::Enter); // enter Sources root
        press(ui::RemoteKey::Down);  // bar -> first list item
        REQUIRE(app->snapshot().state.route == "sources");
        press(ui::RemoteKey::Enter); // open the focused source
        frame(); // poll reports the probe inventory and playback begins
        REQUIRE(app->hud() != nullptr);
    }
    // Right from the transport lands on Audio; Enter opens the chooser, Down
    // moves to the second stream, Enter chooses it.
    void chooseSecondAudio() {
        press(ui::RemoteKey::Right); // skip-forward
        press(ui::RemoteKey::Right); // audio
        REQUIRE(app->hud()->focusedId() == "player-hud-audio");
        press(ui::RemoteKey::Enter);
        REQUIRE(app->snapshot().state.ui.hudMenu == "audio");
        press(ui::RemoteKey::Down);
        press(ui::RemoteKey::Enter);
    }
};

} // namespace

TEST_CASE("playback notice: a refusal survives the chooser closing and reaches the overlay tree") {
    Scene scene("refused");
    scene.openAndPlay();
    scene.player.refusalReason = "audio track 3 is not the routed one";
    scene.chooseSecondAudio();

    // The chooser closed on selection; the reason is on the surface the viewer
    // is watching, in the top-centre band and outside the HUD's focus graph.
    CHECK(scene.app->snapshot().state.ui.hudMenu == "none");
    REQUIRE(scene.app->playbackNotice() != nullptr);
    CHECK(scene.app->playbackNotice()->kind == platform::PlaybackNoticeKind::Refusal);
    CHECK(scene.app->playbackNotice()->reasonCode == "audio_refused");
    CHECK(scene.app->playbackNotice()->attempt == 1);

    const debugapi::Element* notice = findNoticeElement(*scene.app, "playback-notice");
    REQUIRE(notice != nullptr);
    CHECK(notice->text.find("audio track 3 is not the routed one") != std::string::npos);
    const debugapi::Element* reason = findNoticeElement(*scene.app, "playback-notice-reason");
    REQUIRE(reason != nullptr);
    CHECK(reason->text == "audio_refused");
    CHECK(notice->y < 200); // top-centre band, clear of the bottom transport panel

    const json player = playerJson(*scene.app);
    REQUIRE(player["notice"].is_object());
    CHECK(player["notice"]["kind"] == "refusal");
    CHECK(player["notice"]["reasonCode"] == "audio_refused");
    CHECK(player["notice"]["operationId"] == "audio.switch");
    CHECK(player["notice"]["attempt"] == 1);
    CHECK(player["notice"]["ageMs"].get<std::int64_t>() >= 0);

    // Hide the chrome by idle: the notice is still painted by the overlay.
    scene.advance(6000);
    REQUIRE(scene.app->hud() != nullptr);
    CHECK_FALSE(scene.app->hud()->visible());
    CHECK(findNoticeElement(*scene.app, "playback-notice") != nullptr);
    const platform::ShellRuntime::RouteFrame overlay = scene.app->overlayFrame(frameAt(scene.nowMs));
    CHECK_FALSE(overlay.rectangles.empty());
}

TEST_CASE("playback notice: a passive notice never consumes Back (owner ruling 9)") {
    Scene scene("back-order");
    scene.openAndPlay();
    scene.player.refusalReason = "audio track 3 is not the routed one";
    scene.chooseSecondAudio();
    REQUIRE(scene.app->playbackNotice() != nullptr);

    // Open a menu above the notice: Back closes the top sheet and keeps the notice.
    scene.press(ui::RemoteKey::Enter); // focus is still on the Audio control
    REQUIRE(scene.app->snapshot().state.ui.hudMenu == "audio");
    scene.press(ui::RemoteKey::Back);
    CHECK(scene.app->snapshot().state.ui.hudMenu == "none");
    REQUIRE(scene.app->playbackNotice() != nullptr);
    CHECK(scene.player.stopCalls == 0);

    // A notice is passive: with no sheet open, Back hides the interactive HUD
    // (what is on screen), and does not stop to dismiss the notice.
    scene.press(ui::RemoteKey::Back); // hides the chrome
    CHECK_FALSE(scene.app->hud()->visible());
    CHECK(scene.player.stopCalls == 0);

    // A second Back leaves playback; the notice disappears with the surface.
    scene.press(ui::RemoteKey::Back);
    CHECK(scene.player.stopCalls == 1);
    CHECK(scene.app->hud() == nullptr);
}

TEST_CASE("playback notice: a new attempt clears the previous notice") {
    Scene scene("new-attempt");
    scene.openAndPlay();
    scene.player.refusalReason = "audio track 3 is not the routed one";
    scene.chooseSecondAudio();
    REQUIRE(scene.app->playbackNotice() != nullptr);
    CHECK(scene.app->playbackNotice()->attempt == 1);

    // The attempt ends and a second attempt begins: the stale notice is gone.
    scene.player.active = false;
    scene.advance(16);
    REQUIRE(scene.app->hud() == nullptr);
    CHECK(scene.app->playbackNotice() == nullptr);
    CHECK(playerJson(*scene.app)["notice"].is_null());

    scene.player.active = true;
    scene.press(ui::RemoteKey::Enter); // opens the selected source again
    scene.frame(); // the probe inventory is read for the new attempt
    REQUIRE(scene.app->hud() != nullptr);
    CHECK(scene.app->playbackNotice() == nullptr);
    CHECK(findNoticeElement(*scene.app, "playback-notice") == nullptr);
    CHECK(playerJson(*scene.app)["notice"].is_null());

    // A fresh notice names the new attempt, never the old one.
    scene.player.refusalReason = "audio track 3 is not the routed one";
    scene.press(ui::RemoteKey::Right);
    scene.press(ui::RemoteKey::Right);
    REQUIRE(scene.app->hud()->focusedId() == "player-hud-audio");
    scene.press(ui::RemoteKey::Enter);
    REQUIRE(scene.app->snapshot().state.ui.hudMenu == "audio");
    scene.press(ui::RemoteKey::Down);
    scene.press(ui::RemoteKey::Enter);
    REQUIRE(scene.app->playbackNotice() != nullptr);
    CHECK(scene.app->playbackNotice()->attempt == 2);
}

TEST_CASE("playback notice: an expired notice is dropped on a frame boundary") {
    Scene scene("expired");
    scene.openAndPlay();
    scene.player.refusalReason = "audio track 3 is not the routed one";
    scene.chooseSecondAudio();
    const std::int64_t publishedAtMs = scene.nowMs;
    REQUIRE(scene.app->playbackNotice() != nullptr);

    scene.nowMs = publishedAtMs + platform::Application::kNoticeRefusalMs - 1;
    scene.frame();
    REQUIRE(scene.app->playbackNotice() != nullptr);

    scene.nowMs = publishedAtMs + platform::Application::kNoticeRefusalMs;
    scene.frame();
    CHECK(scene.app->playbackNotice() == nullptr);
    CHECK(findNoticeElement(*scene.app, "playback-notice") == nullptr);
    CHECK(playerJson(*scene.app)["notice"].is_null());
}

TEST_CASE("playback notice: a success is published only from the observed fact") {
    Scene scene("success-fact");
    scene.openAndPlay();
    scene.player.admitUnprovenAudio = true;
    scene.chooseSecondAudio();
    // The request was admitted, not proven: the notice says it is switching.
    REQUIRE(scene.app->playbackNotice() != nullptr);
    CHECK(scene.app->playbackNotice()->kind != platform::PlaybackNoticeKind::Success);
    CHECK(playerJson(*scene.app)["notice"]["kind"] == "info");

    // "Applied" without the requested track proven active is still not a fact.
    scene.player.audioSelection.state = player::AudioSelectionState::Applied;
    scene.player.audioSelection.requestedIndex = 3;
    scene.player.audioSelection.activeIndex = 2;
    scene.player.audioSelection.revision += 1;
    scene.frame();
    CHECK(scene.app->playbackNotice()->kind != platform::PlaybackNoticeKind::Success);

    // The session proves the requested stream active: now the success appears.
    scene.player.audioSelection.activeIndex = 3;
    scene.player.audioSelection.revision += 1;
    scene.frame();
    REQUIRE(scene.app->playbackNotice() != nullptr);
    CHECK(scene.app->playbackNotice()->kind == platform::PlaybackNoticeKind::Success);
    CHECK(scene.app->playbackNotice()->reasonCode == "audio_switched");
    CHECK(findNoticeElement(*scene.app, "playback-notice") != nullptr);
    CHECK(findNoticeElement(*scene.app, "playback-notice")->text.find("Audio switched") !=
          std::string::npos);
    CHECK(playerJson(*scene.app)["notice"]["kind"] == "success");
}

TEST_CASE("playback notice: an unproven subtitle selection publishes no success") {
    Scene scene("subtitle-fact");
    scene.openAndPlay();
    scene.player.admitUnprovenSubtitle = true;
    // Right past skip-forward, audio and onto Subtitles, Enter opens, Down
    // reaches the stream.
    scene.press(ui::RemoteKey::Right);
    scene.press(ui::RemoteKey::Right);
    scene.press(ui::RemoteKey::Right);
    REQUIRE(scene.app->hud()->focusedId() == "player-hud-subtitles");
    scene.press(ui::RemoteKey::Enter);
    REQUIRE(scene.app->snapshot().state.ui.hudMenu == "subtitles");
    scene.press(ui::RemoteKey::Down);
    scene.press(ui::RemoteKey::Enter);
    CHECK(scene.app->playbackNotice() == nullptr);
    CHECK(scene.player.subtitlePicks.size() == 1);

    // The session publishes the selection applied: now the success is a fact.
    scene.player.subtitleSelection = player::SelectionResult{4, 4, 1, true, {}};
    scene.frame();
    REQUIRE(scene.app->playbackNotice() != nullptr);
    CHECK(scene.app->playbackNotice()->kind == platform::PlaybackNoticeKind::Success);
    CHECK(scene.app->playbackNotice()->reasonCode == "subtitles_applied");
}

TEST_CASE("playback notice: restored needs proof and a persistent failure outranks success") {
    Scene scene("restore-truth");
    scene.openAndPlay();
    scene.player.audioSelection.state = player::AudioSelectionState::Pending;
    scene.player.audioSelection.requestedIndex = 3;
    scene.player.audioSelection.activeIndex = 2;
    scene.player.audioSelection.revision = 1;
    scene.frame();
    REQUIRE(scene.app->playbackNotice() != nullptr);
    CHECK(scene.app->playbackNotice()->reasonCode == "audio_switching");

    // Restoring is not restored: the notice says only what is known.
    scene.player.audioSelection.state = player::AudioSelectionState::Restoring;
    scene.frame();
    REQUIRE(scene.app->playbackNotice() != nullptr);
    CHECK(scene.app->playbackNotice()->reasonCode == "audio_restoring");
    CHECK(scene.app->playbackNotice()->text.find("restored") == std::string::npos);

    // Observed proven restoration: the refusal names both facts.
    scene.player.audioSelection.state = player::AudioSelectionState::Refused;
    scene.player.audioSelection.reason = "no accepted target audio near the capture point";
    scene.frame();
    REQUIRE(scene.app->playbackNotice() != nullptr);
    CHECK(scene.app->playbackNotice()->kind == platform::PlaybackNoticeKind::Refusal);
    CHECK(scene.app->playbackNotice()->reasonCode == "audio_refused");
    CHECK(scene.app->playbackNotice()->text.find("previous track restored") !=
          std::string::npos);

    // A switch whose restoration failed is persistent, and a later transient
    // success never replaces it.
    scene.player.audioSelection.state = player::AudioSelectionState::Failed;
    scene.player.audioSelection.reason = "the target and the previous track both failed";
    scene.player.audioSelection.revision = 2;
    scene.frame();
    REQUIRE(scene.app->playbackNotice() != nullptr);
    CHECK(scene.app->playbackNotice()->kind == platform::PlaybackNoticeKind::Persistent);
    CHECK(scene.app->playbackNotice()->reasonCode == "audio_switch_failed");
    CHECK(scene.app->playbackNotice()->text.find("restored") == std::string::npos);

    scene.press(ui::RemoteKey::Right); // skip-forward
    scene.press(ui::RemoteKey::Right); // Audio control
    scene.press(ui::RemoteKey::Right); // Subtitles control
    REQUIRE(scene.app->hud()->focusedId() == "player-hud-subtitles");
    scene.press(ui::RemoteKey::Enter);
    REQUIRE(scene.app->snapshot().state.ui.hudMenu == "subtitles");
    scene.press(ui::RemoteKey::Down);
    scene.press(ui::RemoteKey::Enter); // the session confirms the subtitle stream
    CHECK(scene.app->playbackNotice()->kind == platform::PlaybackNoticeKind::Persistent);
    CHECK(scene.app->playbackNotice()->reasonCode == "audio_switch_failed");
}

TEST_CASE("playback notice: never focusable and never in the HUD's focus ids") {
    Scene scene("focus");
    scene.openAndPlay();
    scene.player.refusalReason = "audio track 3 is not the routed one";
    scene.chooseSecondAudio();
    REQUIRE(scene.app->playbackNoticeElement() != nullptr);

    bool anyFocusable = false;
    ui::visitPreorder(*scene.app->playbackNoticeElement(), [&](const ui::Element& e,
                                                              const ui::Element*) {
        if (e.focusable) anyFocusable = true;
    });
    CHECK_FALSE(anyFocusable);

    for (int i = 0; i < 4; ++i) {
        scene.press(ui::RemoteKey::Up);
        CHECK(scene.app->hud()->focusedId().find("playback-notice") == std::string::npos);
        CHECK(scene.app->snapshot().state.focusedElement.find("playback-notice") ==
              std::string::npos);
        scene.press(ui::RemoteKey::Down);
        CHECK(scene.app->hud()->focusedId().find("playback-notice") == std::string::npos);
        CHECK(scene.app->snapshot().state.focusedElement.find("playback-notice") ==
              std::string::npos);
    }
    REQUIRE(scene.app->playbackNotice() != nullptr); // navigating never dismisses it
}

TEST_CASE("playback notice: diagnostics records one event per notice with its reason code") {
    platform::recorder().flush();
    std::uint64_t oldest = 0;
    std::uint64_t latest = 0;
    platform::recorder().eventsRange(&oldest, &latest);

    Scene scene("diagnostics");
    scene.openAndPlay();
    scene.player.refusalReason = "audio track 3 is not the routed one";
    scene.chooseSecondAudio();
    REQUIRE(scene.app->playbackNotice() != nullptr);
    scene.frame(); // another frame of the same notice is not another event

    platform::recorder().flush();
    std::vector<platform::EventRecord> events(32);
    const std::size_t count = platform::recorder().eventsSince(latest, events.data(), events.size());
    int notices = 0;
    platform::EventRecord last{};
    for (std::size_t i = 0; i < count; ++i) {
        if (events[i].code != static_cast<std::uint16_t>(platform::EventCode::UiPlaybackNotice))
            continue;
        ++notices;
        last = events[i];
    }
    CHECK(notices == 1);
    CHECK(last.attempt == 1);
    CHECK(last.a == static_cast<std::int64_t>(platform::PlaybackNoticeReason::AudioRefused));
    CHECK(last.b == static_cast<std::int64_t>(platform::PlaybackNoticeKind::Refusal));
    CHECK(std::string(platform::eventCodeName(platform::EventCode::UiPlaybackNotice)) ==
          "ui.playback.notice");
}
