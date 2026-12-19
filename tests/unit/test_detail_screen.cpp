#include <doctest.h>

#include <optional>
#include <string>
#include <vector>

#include "ui/detail_screen.hpp"

namespace {

using ui::DetailModel;
using ui::DetailProbe;
using ui::DetailScreen;
using ui::DetailVersion;
using ui::FrameTime;
using ui::RemoteKey;
using ui::VersionRow;

const FrameTime kNow{};

DetailVersion version(std::string id, std::string label, bool available = true,
                      std::string reason = {}, std::string uri = {}) {
    return DetailVersion{VersionRow{std::move(id), std::move(label), available, std::move(reason)},
                         std::move(uri)};
}

DetailScreen::Result press(DetailScreen& screen, RemoteKey key) {
    return screen.handleKey(key, kNow);
}

const ui::Element* element(const DetailScreen& screen, const std::string& id) {
    return ui::findElement(screen.root(), id);
}

} // namespace

TEST_CASE("m5 detail shows the library's title, resume state and saved versions") {
    DetailModel model;
    model.itemId = "file:/media/film.mkv:1:2";
    model.title = "Film";
    model.progressFraction = 0.41f;
    model.resumeLabel = "Resume from 41:12";
    model.versions = {version("file:/media/film.mkv:1:2", "/media/film.mkv (local)", true, {},
                              "/media/film.mkv")};
    model.preferredVersionId = "file:/media/film.mkv:1:2";

    DetailScreen screen(model, kNow);
    REQUIRE(element(screen, "detail-title") != nullptr);
    CHECK(element(screen, "detail-title")->text == "Film");
    CHECK(element(screen, "detail-resume")->text == "Resume from 41:12");
    REQUIRE(element(screen, "detail-progress") != nullptr);
    REQUIRE(element(screen, "detail-play") != nullptr);
    CHECK(element(screen, "detail-play")->text == "Resume 0:41:12");
    REQUIRE(element(screen, "detail-start-over") != nullptr);
    CHECK(element(screen, "detail-start-over")->text == "Start Over");
    CHECK(element(screen, ui::VersionPicker::rowIdFor("file:/media/film.mkv:1:2")) == nullptr);
    REQUIRE(element(screen, "detail-versions") != nullptr);
    CHECK(screen.focusedId() == "detail-play");

    // Enter on the action starts the preferred version, by exact id.
    const DetailScreen::Result play = press(screen, RemoteKey::Enter);
    CHECK(play.kind == DetailScreen::Result::Kind::Play);
    CHECK(play.versionId == "file:/media/film.mkv:1:2");

    // Right reaches Start Over; Enter returns the same exact version with the
    // explicit start-over intent (no direct resume shortcut).
    CHECK(press(screen, RemoteKey::Right).kind == DetailScreen::Result::Kind::None);
    CHECK(screen.focusedId() == "detail-start-over");
    const DetailScreen::Result startOver = press(screen, RemoteKey::Enter);
    CHECK(startOver.kind == DetailScreen::Result::Kind::StartOver);
    CHECK(startOver.versionId == "file:/media/film.mkv:1:2");
    CHECK(press(screen, RemoteKey::Back).kind == DetailScreen::Result::Kind::Back);
}

TEST_CASE("m5 detail without a stored resume point says so and offers Play") {
    DetailModel model;
    model.title = "Film";
    model.versions = {version("v1", "/media/film.mkv (local)")};
    model.preferredVersionId = "v1";
    DetailScreen screen(model, kNow);
    CHECK(element(screen, "detail-resume")->text == "No resume point");
    CHECK(element(screen, "detail-progress") == nullptr);
    CHECK(element(screen, "detail-play")->text == "Play");
    CHECK(element(screen, "detail-start-over") == nullptr);
}

TEST_CASE("p0-7 detail resume button formats H:MM:SS only for an offerable point") {
    DetailModel model;
    model.title = "Film";
    model.versions = {version("v1", "/media/film.mkv (local)")};
    model.preferredVersionId = "v1";
    model.resumeLabel = "Resume from 1:02:03";
    model.resumePositionNs = (3600 + 2 * 60 + 3) * 1'000'000'000LL;
    DetailScreen screen(model, kNow);
    CHECK(element(screen, "detail-play")->text == "Resume 1:02:03");
    CHECK(element(screen, "detail-resume")->text == "Resume from 1:02:03");
    REQUIRE(element(screen, "detail-start-over") != nullptr);

    // A link problem suppresses the offerable resume label/action.
    model.linkProblem = "the link this item was watched from is no longer saved";
    DetailScreen blocked(model, kNow);
    CHECK(element(blocked, "detail-play")->text == "Play");
    CHECK(element(blocked, "detail-start-over") == nullptr);
    CHECK(element(blocked, "detail-resume")->text.find("no longer saved") != std::string::npos);
}

TEST_CASE("m5 detail shows only what the probe reported") {
    DetailModel unprobed;
    unprobed.title = "Film";
    unprobed.versions = {version("v1", "/media/film.mkv (local)")};
    unprobed.preferredVersionId = "v1";
    DetailScreen without(unprobed, kNow);
    // No probe answered: no summary section and no chapter line, never a zero.
    CHECK(element(without, "detail-probe") == nullptr);
    CHECK(element(without, "detail-probe-video") == nullptr);
    CHECK(element(without, "detail-probe-chapters") == nullptr);

    DetailModel model = unprobed;
    DetailProbe probe;
    probe.videoCodec = "h264";
    probe.width = 1920;
    probe.height = 1080;
    probe.audioTracks = 2;
    probe.subtitleTracks = 1;
    probe.chaptersKnown = true;
    probe.chapterCount = 3;
    model.probe = probe;
    DetailScreen screen(model, kNow);
    REQUIRE(element(screen, "detail-probe") != nullptr);
    CHECK(element(screen, "detail-probe-video")->text == "h264 · 1920x1080");
    CHECK(element(screen, "detail-probe-audio")->text == "2 audio tracks");
    CHECK(element(screen, "detail-probe-subtitles")->text == "1 subtitle track");
    CHECK(element(screen, "detail-probe-chapters")->text == "3 chapters");
}

TEST_CASE("m5 detail names an unprobed codec and resolution unknown instead of inventing them") {
    DetailModel model;
    model.title = "Film";
    model.versions = {version("v1", "/media/film.mkv (local)")};
    model.preferredVersionId = "v1";
    DetailProbe probe; // the probe reported, but named neither a codec nor a size
    probe.chaptersKnown = true;
    probe.chapterCount = 0;
    model.probe = probe;
    DetailScreen screen(model, kNow);
    CHECK(element(screen, "detail-probe-video")->text == "codec unknown · resolution unknown");
    CHECK(element(screen, "detail-probe-audio")->text == "no audio tracks");
    CHECK(element(screen, "detail-probe-subtitles")->text == "no subtitle tracks");
    CHECK(element(screen, "detail-probe-chapters")->text == "no chapters");
}

TEST_CASE("m5 an unavailable version is shown with its reason and cannot play") {
    DetailModel model;
    model.title = "Film";
    model.versions = {
        version("gone", "/media/gone.mkv (local)", false, "source is unavailable"),
        version("here", "http://host/film.mkv (http)"),
    };
    model.preferredVersionId = "here";
    DetailScreen screen(model, kNow);
    // The unavailable row is visible in Versions, with its reason, and is not focusable.
    REQUIRE(press(screen, RemoteKey::Down).kind == DetailScreen::Result::Kind::None);
    REQUIRE(press(screen, RemoteKey::Enter).kind == DetailScreen::Result::Kind::OpenVersions);
    const std::string goneRow = ui::VersionPicker::rowIdFor("gone");
    const std::string hereRow = ui::VersionPicker::rowIdFor("here");
    REQUIRE(element(screen, goneRow) != nullptr);
    CHECK(element(screen, goneRow)->text ==
          "/media/gone.mkv (local) - source is unavailable");
    CHECK_FALSE(element(screen, goneRow)->focusable);
    // Opening skips it: focus lands on the version that can start.
    CHECK(screen.focusedId() == hereRow);
    const DetailScreen::Result play = press(screen, RemoteKey::Enter);
    CHECK(play.kind == DetailScreen::Result::Kind::Play);
    CHECK(play.versionId == "here"); // the exact id, not the preferred one
}

TEST_CASE("m5 detail with no playable version offers no play action") {
    DetailModel model;
    model.title = "Film";
    model.versions = {version("gone", "/media/gone.mkv (local)", false, "source is unavailable")};
    DetailScreen screen(model, kNow);
    CHECK(element(screen, "detail-play") == nullptr);
    CHECK(element(screen, "detail-no-version") == nullptr); // the row itself is the truth
    CHECK(screen.focusedId() == "detail-versions");
    CHECK(press(screen, RemoteKey::Enter).kind == DetailScreen::Result::Kind::OpenVersions);
    CHECK(screen.focusedId() == "versions-back");
    CHECK(press(screen, RemoteKey::Back).kind == DetailScreen::Result::Kind::CloseVersions);
    CHECK(screen.focusedId() == "detail-versions");
    CHECK(press(screen, RemoteKey::Back).kind == DetailScreen::Result::Kind::Back);
}

TEST_CASE("m5 detail with no saved version says so") {
    DetailModel model;
    model.title = "Film";
    DetailScreen screen(model, kNow);
    CHECK(element(screen, "detail-no-version")->text == "No saved version for this item");
    CHECK(element(screen, "detail-play") == nullptr);
}

TEST_CASE("m5 detail keeps focus when the probe summary arrives behind the player") {
    DetailModel model;
    model.title = "Film";
    model.versions = {version("v1", "/media/film.mkv (local)")};
    model.preferredVersionId = "v1";
    DetailScreen screen(model, kNow);
    REQUIRE(press(screen, RemoteKey::Down).kind == DetailScreen::Result::Kind::None);
    REQUIRE(press(screen, RemoteKey::Enter).kind == DetailScreen::Result::Kind::OpenVersions);
    const std::string v1Row = ui::VersionPicker::rowIdFor("v1");
    REQUIRE(screen.focusedId() == v1Row);

    DetailProbe probe;
    probe.videoCodec = "h264";
    probe.width = 1280;
    probe.height = 720;
    model.probe = probe;
    screen.refresh(model, kNow);
    CHECK(screen.focusedId() == v1Row);
    CHECK(element(screen, "detail-probe-video") == nullptr);
    REQUIRE(press(screen, RemoteKey::Back).kind == DetailScreen::Result::Kind::CloseVersions);
    CHECK(screen.focusedId() == "detail-versions");
    CHECK(element(screen, "detail-probe-video")->text == "h264 · 1280x720");
}


TEST_CASE("h1 detail binds focus and activation to the stable version id across reorder") {
    DetailModel model;
    model.title = "Film";
    model.versions = {version("v1", "first cut"), version("v2", "second cut")};
    model.preferredVersionId = "v1";
    DetailScreen screen(model, kNow);
    REQUIRE(screen.focusedId() == "detail-play");
    REQUIRE(press(screen, RemoteKey::Down).kind == DetailScreen::Result::Kind::None);
    REQUIRE(press(screen, RemoteKey::Enter).kind == DetailScreen::Result::Kind::OpenVersions);
    const std::string v1Row = ui::VersionPicker::rowIdFor("v1");
    REQUIRE(screen.focusedId() == v1Row);
    CHECK(press(screen, RemoteKey::Enter).versionId == "v1");

    // The saved list reorders underneath the same visual slot. Focus stays on
    // the stable version id, and activation still chooses that exact version.
    model.versions = {version("v2", "second cut"), version("v1", "first cut")};
    screen.refresh(model, kNow);
    CHECK(screen.focusedId() == v1Row);
    const DetailScreen::Result selected = press(screen, RemoteKey::Enter);
    CHECK(selected.kind == DetailScreen::Result::Kind::Play);
    CHECK(selected.versionId == "v1");

    // Removing the focused version falls back to a safe named action, never to
    // a different edition occupying the same index.
    model.versions = {version("v2", "second cut")};
    model.preferredVersionId = "v2";
    screen.refresh(model, kNow);
    CHECK(screen.focusedId() == "versions-back");
    CHECK(press(screen, RemoteKey::Enter).kind == DetailScreen::Result::Kind::CloseVersions);
    CHECK(screen.focusedId() == "detail-versions");
}

TEST_CASE("m1 status text is not a checkpoint and Detail carries explicit intents") {
    DetailModel fresh;
    fresh.title = "Fresh Ether";
    fresh.resumeLabel = "Ether direct play";
    fresh.versions = {version("ether:item:9001", "2160p")};
    fresh.preferredVersionId = "ether:item:9001";
    DetailScreen screen(fresh, kNow);
    CHECK(element(screen, "detail-play")->text == "Play");
    CHECK(element(screen, "detail-start-over") == nullptr);
    const DetailScreen::Result play = press(screen, RemoteKey::Enter);
    CHECK(play.kind == DetailScreen::Result::Kind::Play);
    CHECK(play.intent == media::PlayIntent::PlayDefault);
    CHECK_FALSE(play.checkpointNs.has_value());

    DetailModel resumed = fresh;
    resumed.checkpointNs = 41LL * 60 * 1'000'000'000;
    resumed.resumeLabel = "Resume from 41:00";
    DetailScreen withResume(resumed, kNow);
    CHECK(element(withResume, "detail-play")->text == "Resume 0:41:00");
    REQUIRE(element(withResume, "detail-start-over") != nullptr);
    const DetailScreen::Result resume = press(withResume, RemoteKey::Enter);
    CHECK(resume.intent == media::PlayIntent::ResumeExact);
    CHECK(resume.checkpointNs == std::optional<std::int64_t>(41LL * 60 * 1'000'000'000));
    REQUIRE(press(withResume, RemoteKey::Right).kind == DetailScreen::Result::Kind::None);
    const DetailScreen::Result startOver = press(withResume, RemoteKey::Enter);
    CHECK(startOver.kind == DetailScreen::Result::Kind::StartOver);
    CHECK(startOver.intent == media::PlayIntent::StartOver);
    CHECK(startOver.checkpointNs == std::optional<std::int64_t>(0));
}

TEST_CASE("Versions scrolls before choosing an edition outside the first page") {
    DetailModel model;
    model.title = "Film";
    for (int i = 1; i <= 14; ++i) {
        const auto id = std::to_string(i);
        model.versions.push_back(version(id, "Cut " + id, i != 9, "Unavailable"));
    }
    model.preferredVersionId = "1";
    DetailScreen screen(model, kNow);
    press(screen, RemoteKey::Down);
    CHECK(screen.focusedId() == "detail-versions");
    press(screen, RemoteKey::Up);
    CHECK(screen.focusedId() == "detail-play");
    press(screen, RemoteKey::Down);
    REQUIRE(press(screen, RemoteKey::Enter).kind == DetailScreen::Result::Kind::OpenVersions);
    CHECK(element(screen, ui::VersionPicker::rowIdFor("10")) == nullptr);
    for (int i = 0; i < 8; ++i) press(screen, RemoteKey::Down);
    REQUIRE(screen.focusedId() == ui::VersionPicker::rowIdFor("10"));
    REQUIRE(element(screen, screen.focusedId()) != nullptr);
    CHECK(press(screen, RemoteKey::Enter).versionId == "10");
}

TEST_CASE("A loading placeholder never takes focus from the arriving primary action") {
    DetailModel model;
    model.title = "Film";
    model.versionsLoading = true;
    model.versions = {version("pending", "Loading", false)};
    DetailScreen screen(model, kNow);
    CHECK(element(screen, "detail-versions") == nullptr);
    CHECK(element(screen, "detail-play") == nullptr);
    CHECK(press(screen, RemoteKey::Enter).kind == DetailScreen::Result::Kind::None);
    model.versionsLoading = false;
    model.versions = {version("1", "Cut 1")};
    model.preferredVersionId = "1";
    screen.refresh(model, kNow);
    REQUIRE(screen.focusedId() == "detail-play");
    CHECK(press(screen, RemoteKey::Enter).versionId == "1");
}
