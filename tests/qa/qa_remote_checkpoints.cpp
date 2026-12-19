#include <doctest.h>

#include <chrono>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "media/redact.hpp"
#include "media/sources_model.hpp"
#include "platform/application.hpp"
#include "ui/shell_paint.hpp"
#include "ui/theme.hpp"

namespace {
using ui::RemoteKey;
constexpr int64_t second = 1'000'000'000;

struct RestoreDisplay {
    ui::theme::DisplaySettings previous = ui::theme::displaySettings();
    ~RestoreDisplay() { ui::theme::setDisplaySettings(previous); }
};
} // namespace

/// Two episodes stopped at the same intro boundary on a rotating download
/// link. Choose Episode One from Continue Watching after the link rotates
/// back to Episode Two. Matching clocks cannot substitute for matching files.
TEST_CASE("QA matching resume times cannot authorize another episode") {
    const std::string uri = "https://cdn.test/current.mkv?sig=QA_ONLY";
    constexpr auto strength = media::IdentityStrength::Verified;
    constexpr int64_t checkpoint = 90 * second;
    auto library = std::make_shared<media::LibraryStore>();
    const auto save = [&](const char* id, const char* title, int time) {
        library->recordProgress(id, title, media::redactUri(uri), strength, checkpoint,
                                2700 * second, time, media::sourceIdFor(uri));
    };
    save("verified-B", "Episode Two", 1000);
    save("verified-A", "Episode One", 2000);
    for (const std::string identity : {"verified-A", "verified-B"}) {
        ui::FrameTime now{};
        std::vector<int64_t> starts;
        platform::PlayerBinding binding;
        binding.open = [&](const auto& link, const auto&, auto&) {
            REQUIRE(link == uri);
            return platform::PlayerBinding::OpenState::AwaitingStartDecision;
        };
        binding.probe = [&] {
            platform::ProbeFacts probe;
            probe.resourceIdentity = identity;
            probe.identityStrength = strength;
            return probe;
        };
        // main.cpp queries the history for the bytes the probe just identified.
        binding.resumeFacts = [&](const auto&) {
            const auto* entry = library->find(identity);
            REQUIRE(entry);
            return platform::ResumeFacts{entry->id, entry->identityStrength, entry->watched,
                                         entry->positionNs};
        };
        binding.start = [&](int64_t start, int, auto&) { starts.push_back(start); return true; };
        binding.stop = [](const auto&, auto&) { return true; };
        binding.active = [] { return true; };
        binding.hudModel = [] { return ui::PlayerHudModel{}; };
        platform::Application app(std::make_unique<platform::ShellRuntime>(now), std::move(binding));
        const auto frame = [&] { app.step(now += std::chrono::milliseconds(20), {true, "qa"}); };
        REQUIRE(app.submit({platform::AppCommand::Kind::AddSource, RemoteKey::Enter, uri}).accepted);
        frame();
        app.setLibrary(library);
        REQUIRE(app.snapshot().state.focusedElement == "home-cw-0");
        REQUIRE(app.enqueue(RemoteKey::Enter));
        frame();
        const auto label = [&](const char* id) {
            for (const auto& e : app.snapshot().state.elements)
                if (e.visible && e.id == id) return e.text;
            return std::string{};
        };
        const auto title = label("detail-title");
        const auto button = label("detail-play");
        REQUIRE(title == "Episode One");
        REQUIRE(button == "Resume 0:01:30");
        REQUIRE(app.snapshot().state.focusedElement == "detail-play");
        REQUIRE(app.enqueue(RemoteKey::Enter));
        frame();
        frame();
        CAPTURE(title);
        CAPTURE(button);
        CAPTURE(identity);
        CAPTURE(app.snapshot().state.resume.identityKnown);
        CAPTURE(starts.empty() ? -1 : starts.front());
        if (identity == "verified-A") REQUIRE(starts == std::vector<int64_t>{checkpoint});
        else CHECK(starts.size() == 0);
    }
}

/// With Large text on, pause an hour into a film and step the scrub
/// preview forward twice. The painted clock must distinguish the two
/// destinations before OK. Ignore changes in the marker's screen position.
TEST_CASE("QA Large text keeps ten second scrub previews distinguishable") {
    RestoreDisplay restore;
    ui::theme::setDisplaySettings({.textSize = ui::theme::TextSizePreset::Large});
    ui::TextEngine font;
    REQUIRE(font.setFontFile(SILO_FIXTURE_DIR "/DejaVuSans.ttf"));
    font.setPixelSize(28);
    ui::PlayerHudModel model;
    model.paused = true;
    model.positionNs = 3600 * second;
    model.durationNs = 7200 * second;
    ui::PlayerHud hud(model, {});
    // From Play, Up crosses -10s before reaching the timeline.
    for (auto key : {RemoteKey::Up, RemoteKey::Up, RemoteKey::Enter})
        REQUIRE(hud.handleKey(key, {}).kind == ui::PlayerHud::Result::Kind::None);
    REQUIRE(hud.focusedId() == "player-hud-track");
    const auto step = [&](int64_t target) {
        REQUIRE(hud.handleKey(RemoteKey::Right, {}).kind == ui::PlayerHud::Result::Kind::None);
        REQUIRE(hud.scrubPreviewNs() == target);
        const auto* label = ui::findElement(hud.root(), ui::PlayerHud::kScrubPreviewId);
        REQUIRE(label);
        REQUIRE(label->visible);
        ui::FramePainter painter;
        painter.beginFrame();
        painter.append(*label, {.engine = &font});
        const auto frame = painter.finish();
        REQUIRE_MESSAGE(painter.textOk(), painter.textError());
        std::vector<ui::Rect> cells;
        for (const auto& glyph : frame.glyphs) cells.push_back(glyph.source);
        REQUIRE_FALSE(cells.empty());
        return std::pair{label->text, cells};
    };
    const auto first = step(3610 * second);
    const auto next = step(3620 * second);
    REQUIRE(first.first != next.first);
    const auto commit = hud.handleKey(RemoteKey::Enter, {});
    REQUIRE(commit.kind == ui::PlayerHud::Result::Kind::SeekTo);
    REQUIRE(commit.positionNs == 3620 * second);
    CAPTURE(first.first);
    CAPTURE(next.first);
    CAPTURE(first.second.size());
    CAPTURE(commit.positionNs);
    const bool sameGlyphs = first.second == next.second;
    CHECK_FALSE(sameGlyphs);
}
