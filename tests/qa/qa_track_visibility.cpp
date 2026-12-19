#include <doctest.h>

#include <chrono>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "platform/application.hpp"
#include "ui/shell_paint.hpp"

namespace {
using ui::RemoteKey;

struct Film {
    ui::FrameTime now{};
    platform::ProbeFacts probe;
    player::SelectionResult subtitles;
    std::unique_ptr<platform::Application> app;
    int starts = 0;

    Film() {
        player::StreamInfo video;
        video.kind = player::StreamKind::Video;
        video.index = 0;
        video.codecName = "hevc";
        video.width = 3840;
        video.height = 2160;
        probe.streams.push_back(video);
    }

    void audio(std::string language, std::string title = {}, std::string codec = "ac3") {
        player::StreamInfo stream;
        stream.kind = player::StreamKind::Audio;
        stream.index = static_cast<int>(probe.streams.size());
        stream.language = language;
        stream.title = title;
        stream.codecName = codec;
        stream.channels = 6;
        stream.sampleRate = 48000;
        probe.streams.push_back(stream);
    }

    void frame() { app->step(now += std::chrono::milliseconds(20), {true, "qa-window"}); }
    void press(RemoteKey key) {
        REQUIRE(app->enqueue(key));
        frame();
    }
    const ui::TrackMenu& menu() const {
        REQUIRE(app->hud());
        REQUIRE(app->hud()->trackMenu());
        return *app->hud()->trackMenu();
    }
    void open() {
        const auto plan = player::planPlaybackRoute(probe.streams, 7200'000'000'000);
        probe.audioChoiceRequired = plan.disposition == player::RouteDisposition::AudioChoiceRequired;
        REQUIRE_MESSAGE((plan.playable() || probe.audioChoiceRequired), plan.error);
        platform::PlayerBinding binding;
        binding.open = [](const auto&, const auto&, auto&) {
            return platform::PlayerBinding::OpenState::AwaitingStartDecision;
        };
        binding.probe = [this] { return probe; };
        binding.start = [this](int64_t, int, auto&) { ++starts; return true; };
        binding.active = [] { return true; };
        binding.playingObserved = [this] { return starts > 0; };
        binding.hudModel = [] {
            ui::PlayerHudModel model;
            model.positionNs = 75'000'000'000;
            model.durationNs = 7200'000'000'000;
            return model;
        };
        binding.audioSelection = [active = plan.audio.streamIndex] {
            player::AudioSelectionResult selection;
            selection.activeIndex = active;
            return selection;
        };
        binding.subtitleSelection = [this] { return subtitles; };
        binding.selectSubtitle = [this](int index, auto&) {
            // Admission precedes the subtitle worker installing the first decoder.
            subtitles.requested = index;
            return true;
        };
        app = std::make_unique<platform::Application>(
            std::make_unique<platform::ShellRuntime>(now), std::move(binding));
        const std::string uri = "https://cdn.test/feature.mkv";
        for (auto action : {platform::AppCommand::Kind::AddSource,
                            platform::AppCommand::Kind::OpenSource}) {
            REQUIRE(app->submit({action, RemoteKey::Enter, uri}).accepted);
            frame();
        }
    }
};
} // namespace

/// Open Audio on a multilingual disc with matching muxer titles. French
/// and Spanish must still look different after the TV label is shortened.
TEST_CASE("QA painted dub labels distinguish languages after a long mix title") {
    ui::TextEngine font;
    REQUIRE(font.setFontFile(SILO_FIXTURE_DIR "/DejaVuSans.ttf"));
    font.setPixelSize(28);
    ui::FramePainter painter;
    const auto compare = [&](const std::string& title) {
        Film film;
        film.audio("eng");
        film.audio("fra", title);
        film.audio("spa", title);
        film.open();
        REQUIRE(film.starts == 1);
        film.press(RemoteKey::Right);
        film.press(RemoteKey::Right);
        film.press(RemoteKey::Enter);
        const auto& menu = film.menu();
        REQUIRE(menu.focusedRow() == 0);
        const auto cells = [&](const char* id) {
            const auto* row = ui::findElement(menu.root(), id);
            REQUIRE(row);
            REQUIRE(row->visible);
            REQUIRE(row->focusable);
            painter.beginFrame();
            painter.append(*row, {.engine = &font});
            const auto frame = painter.finish();
            REQUIRE_MESSAGE(painter.textOk(), painter.textError());
            std::vector<ui::Rect> glyphs;
            for (const auto& glyph : frame.glyphs) glyphs.push_back(glyph.source);
            REQUIRE_FALSE(glyphs.empty());
            return glyphs;
        };
        const auto french = cells("track-row-1");
        const auto spanish = cells("track-row-2");
        CAPTURE(title);
        CAPTURE(menu.model().rows.at(1).detail);
        CAPTURE(menu.model().rows.at(2).detail);
        CAPTURE(french.size());
        CAPTURE(spanish.size());
        const bool identical = french == spanish;
        CHECK_FALSE(identical);
    };
    compare("5.1");
    compare("Dolby Digital Surround 5.1 - Theatrical Mix - 640 kbps");
}

/// A remux lists the original Japanese TrueHD mix after six AC3 dubs.
/// Scroll to the bottom of the required chooser to find why it cannot play.
TEST_CASE("QA the remote can reveal a refused original below six playable dubs") {
    Film film;
    for (const char* language : {"eng", "fra", "spa", "ita", "deu", "por"})
        film.audio(language);
    film.audio("jpn", "Original", "truehd");
    film.probe.streams.back().defaultTrack = true;
    film.open();
    REQUIRE(film.probe.audioChoiceRequired);
    const auto& rows = film.menu().model().rows;
    REQUIRE(rows.size() == 7);
    REQUIRE_FALSE(rows.back().supported);
    REQUIRE_FALSE(rows.back().refusalReason.empty());
    const auto hasLabel = [&](const std::string& text) {
        for (const auto& element : film.app->snapshot().state.elements)
            if (element.visible && element.text.find(text) != std::string::npos)
                return true;
        return false;
    };
    REQUIRE(hasLabel("por"));
    bool shown = hasLabel("Original");
    for (int step = 0; step < 10; ++step) {
        film.press(RemoteKey::Down);
        shown |= hasLabel("Original");
    }
    REQUIRE(film.starts == 0);
    CAPTURE(film.menu().focusedRow());
    CAPTURE(film.menu().windowStart());
    CAPTURE(film.menu().model().rows.back().refusalReason);
    CHECK(shown);
}

/// Turn on French captions for the first time and reopen Subtitles
/// before installation completes. Show the outstanding request until applied.
TEST_CASE("QA first subtitle selection stays pending while its decoder starts") {
    Film film;
    film.audio("eng");
    player::StreamInfo captions;
    captions.kind = player::StreamKind::Subtitle;
    captions.index = 2;
    captions.codecName = "subrip";
    captions.language = "fra";
    film.probe.streams.push_back(captions);
    film.open();
    for (int i = 0; i < 3; ++i) film.press(RemoteKey::Right);
    film.press(RemoteKey::Enter);
    REQUIRE(film.menu().focusedRow() == 0);
    film.press(RemoteKey::Down);
    film.press(RemoteKey::Enter);
    REQUIRE(film.subtitles.requested == captions.index);
    REQUIRE_FALSE(film.subtitles.appliedKnown);
    film.press(RemoteKey::Enter);
    {
        const auto& menu = film.menu();
        const auto* off = ui::findElement(menu.root(), "track-row-0");
        const auto* french = ui::findElement(menu.root(), "track-row-1");
        REQUIRE(off);
        REQUIRE(french);
        CAPTURE(off->text);
        CAPTURE(french->text);
        CAPTURE(film.subtitles.requested);
        CHECK(menu.model().pendingIndex == 0);
    }
    film.subtitles.applied = captions.index;
    film.subtitles.appliedKnown = true;
    ++film.subtitles.revision;
    film.frame();
    CHECK(film.menu().model().activeIndex == 0);
    CHECK(film.menu().model().pendingIndex == -1);
}
