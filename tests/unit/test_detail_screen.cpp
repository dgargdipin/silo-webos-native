#include <doctest.h>

#include <optional>
#include <string>
#include <vector>

#include "ui/detail_screen.hpp"
#include "ui/detail_version_menu.hpp"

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
    CHECK(element(screen, ui::VersionPicker::rowIdFor("file:/media/film.mkv:1:2"))->text ==
          "/media/film.mkv (local)");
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
    // The unavailable row is visible with its reason, and not focusable.
    const std::string goneRow = ui::VersionPicker::rowIdFor("gone");
    const std::string hereRow = ui::VersionPicker::rowIdFor("here");
    REQUIRE(element(screen, goneRow) != nullptr);
    CHECK(element(screen, goneRow)->text ==
          "/media/gone.mkv (local) - source is unavailable");
    CHECK_FALSE(element(screen, goneRow)->focusable);
    // Down skips it: focus lands on the version that can start.
    CHECK(press(screen, RemoteKey::Down).kind == DetailScreen::Result::Kind::None);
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
    CHECK(screen.focusedId().empty()); // nothing to activate; Back still works
    CHECK(press(screen, RemoteKey::Enter).kind == DetailScreen::Result::Kind::None);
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
    const std::string v1Row = ui::VersionPicker::rowIdFor("v1");
    REQUIRE(screen.focusedId() == v1Row);

    DetailProbe probe;
    probe.videoCodec = "h264";
    probe.width = 1280;
    probe.height = 720;
    model.probe = probe;
    screen.refresh(model, kNow);
    CHECK(screen.focusedId() == v1Row);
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
    CHECK(screen.focusedId() == "detail-play");
    CHECK(press(screen, RemoteKey::Enter).versionId == "v2");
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

TEST_CASE("Series show page renders season pills, 16:9 episode shelf, and spotlight") {
    DetailModel model;
    model.itemId = "show:mentalist";
    model.title = "The Mentalist";
    model.overview = "A former psychic helps solve crimes.";
    model.resumeLabel = "2008 · 7 Seasons";
    model.isSeriesView = true;
    model.selectedSeasonNumber = 1;
    model.seasons = {
        {1, "Season 1", 6},
        {2, "Season 2", 6},
        {3, "Season 3", 6},
    };
    for (int i = 1; i <= 6; ++i) {
        ui::DetailEpisodeCard ep;
        ep.id = "ether-episode:s1e" + std::to_string(i);
        ep.seasonNumber = 1;
        ep.episodeNumber = i;
        ep.title = "Episode " + std::to_string(i);
        ep.overview = "Synopsis for episode " + std::to_string(i);
        ep.runtimeMinutes = 43;
        ep.played = i == 1;
        ep.inProgress = i == 2;
        if (i == 2) {
            ep.progressFraction = 0.45f;
            ep.resumeLabel = "22m left";
        }
        model.episodes.push_back(std::move(ep));
    }
    model.primaryEpisodeId = "ether-episode:s1e2";
    model.primaryEpisodeLabel = "Resume S1 · E2";

    DetailScreen screen(model, kNow);
    REQUIRE(element(screen, "detail-play") != nullptr);
    CHECK(element(screen, "detail-play")->text == "Resume S1 · E2");
    REQUIRE(element(screen, "detail-seasons-bar") != nullptr);
    REQUIRE(element(screen, "detail-episodes-shelf") != nullptr);
    CHECK(element(screen, "detail-ep:ether-episode:s1e2") != nullptr);
    CHECK(element(screen, "detail-ep:ether-episode:s1e2-progress") != nullptr);

    // Down from primary CTA lands on active season pill.
    REQUIRE(press(screen, RemoteKey::Down).kind == DetailScreen::Result::Kind::None);
    CHECK(screen.focusedId() == "detail-season:1");

    // Right on season bar switches season immediately.
    const DetailScreen::Result sw = press(screen, RemoteKey::Right);
    CHECK(sw.kind == DetailScreen::Result::Kind::SelectSeason);
    CHECK(sw.seasonNumber == 2);
    CHECK(screen.focusedId() == "detail-season:2");

    // Moving back Left returns to Season 1; Enter jumps straight down to episodes.
    CHECK(press(screen, RemoteKey::Left).seasonNumber == 1);
    REQUIRE(press(screen, RemoteKey::Enter).kind == DetailScreen::Result::Kind::None);
    CHECK(screen.focusedId() == "detail-ep:ether-episode:s1e1");
    CHECK(element(screen, "detail-ep-spotlight-overview")->text == "Synopsis for episode 1");

    // Right slides across shelf and updates spotlight text.
    for (int i = 0; i < 5; ++i) {
        REQUIRE(press(screen, RemoteKey::Right).kind == DetailScreen::Result::Kind::None);
    }
    CHECK(screen.focusedId() == "detail-ep:ether-episode:s1e6");
    CHECK(element(screen, "detail-ep-spotlight-overview")->text == "Synopsis for episode 6");

    // Enter on an episode card returns its exact Play id.
    const DetailScreen::Result open = press(screen, RemoteKey::Enter);
    CHECK(open.kind == DetailScreen::Result::Kind::Play);
    CHECK(open.versionId == "ether-episode:s1e6");
}

TEST_CASE("Alternate version rows default to resume and offer Start Over via long press") {
    constexpr std::int64_t kPosNs = (20LL * 60 + 17) * 1'000'000'000LL;
    DetailModel model;
    model.itemId = "4000059200030020";
    model.title = "Redacted";
    model.checkpointNs = kPosNs;
    model.resumeLabel = "Resume from 20:17";
    model.preferredVersionId = "ether:4000059200030020:lullozzo";
    model.versions = {
        version("ether:4000059200030020:lullozzo", "1080p - Lullozzo"),
        version("ether:4000059200030020:visum", "1080p AMZN WEBRip - ViSUM"),
    };

    DetailScreen screen(model, kNow);
    REQUIRE(element(screen, "detail-versions-title") != nullptr);
    CHECK(element(screen, "detail-versions-title")->text.find("Hold OK for Start Over") !=
          std::string::npos);

    // Move to preferred row -> ResumeExact.
    REQUIRE(press(screen, RemoteKey::Down).kind == DetailScreen::Result::Kind::None);
    CHECK(screen.focusedId() == ui::VersionPicker::rowIdFor("ether:4000059200030020:lullozzo"));
    const DetailScreen::Result prefPlay = press(screen, RemoteKey::Enter);
    CHECK(prefPlay.kind == DetailScreen::Result::Kind::Play);
    CHECK(prefPlay.intent == media::PlayIntent::ResumeExact);
    CHECK(prefPlay.checkpointNs == std::optional<std::int64_t>(kPosNs));

    // Move to alternate ViSUM row -> Enter defaults to StartAtChapter with saved checkpoint.
    REQUIRE(press(screen, RemoteKey::Down).kind == DetailScreen::Result::Kind::None);
    CHECK(screen.focusedId() == ui::VersionPicker::rowIdFor("ether:4000059200030020:visum"));
    const DetailScreen::Result altPlay = press(screen, RemoteKey::Enter);
    CHECK(altPlay.kind == DetailScreen::Result::Kind::Play);
    CHECK(altPlay.versionId == "ether:4000059200030020:visum");
    CHECK(altPlay.intent == media::PlayIntent::StartAtChapter);
    CHECK(altPlay.checkpointNs == std::optional<std::int64_t>(kPosNs));

    // Long press on alternate row opens VersionOptions menu carrying label + resume position.
    const DetailScreen::Result opts = press(screen, RemoteKey::LongPress);
    CHECK(opts.kind == DetailScreen::Result::Kind::VersionOptions);
    CHECK(opts.versionId == "ether:4000059200030020:visum");
    CHECK(opts.versionLabel == "1080p AMZN WEBRip - ViSUM");
    CHECK(opts.intent == media::PlayIntent::StartAtChapter);
    CHECK(opts.checkpointNs == std::optional<std::int64_t>(kPosNs));

    // Unmatched preferred pin still resumes alternate explicit rows via alternateResumeNs.
    DetailModel unmatched;
    unmatched.itemId = "4000059200030020";
    unmatched.title = "Redacted";
    unmatched.resumeLabel = "Pinned version unavailable";
    unmatched.alternateResumeNs = kPosNs;
    unmatched.versions = {
        version("ether:4000059200030020:visum", "1080p AMZN WEBRip - ViSUM"),
        version("ether:live-versions", "Find all versions"),
    };
    DetailScreen unmatchedScreen(unmatched, kNow);
    CHECK(element(unmatchedScreen, "detail-play") == nullptr);
    CHECK(element(unmatchedScreen, "detail-resume")->text == "Pinned version unavailable");
    const DetailScreen::Result fallbackPlay = press(unmatchedScreen, RemoteKey::Enter);
    CHECK(fallbackPlay.kind == DetailScreen::Result::Kind::Play);
    CHECK(fallbackPlay.versionId == "ether:4000059200030020:visum");
    CHECK(fallbackPlay.intent == media::PlayIntent::StartAtChapter);
    CHECK(fallbackPlay.checkpointNs == std::optional<std::int64_t>(kPosNs));

    // Non-version helper row ("ether:live-versions") does not carry resume or open options.
    REQUIRE(press(unmatchedScreen, RemoteKey::Down).kind == DetailScreen::Result::Kind::None);
    const DetailScreen::Result liveRow = press(unmatchedScreen, RemoteKey::Enter);
    CHECK(liveRow.intent == media::PlayIntent::PlayDefault);
    CHECK_FALSE(liveRow.checkpointNs.has_value());
    CHECK(press(unmatchedScreen, RemoteKey::LongPress).kind == DetailScreen::Result::Kind::None);

    // DetailVersionMenu defaults to Resume, moves down to Play from beginning, and cancels on Back.
    ui::DetailVersionMenu menu("ether:4000059200030020:visum",
                               "1080p AMZN WEBRip - ViSUM", kPosNs,
                               media::PlayIntent::StartAtChapter, kNow);
    REQUIRE(ui::findElement(menu.root(), "ver-menu-resume") != nullptr);
    CHECK(ui::findElement(menu.root(), "ver-menu-resume")->text == "Resume 0:20:17");
    CHECK(ui::findElement(menu.root(), "ver-menu-start-over")->text == "Play from beginning");
    CHECK(menu.focusedId() == "ver-menu-resume");
    CHECK(menu.handleKey(RemoteKey::Down, kNow) == ui::DetailVersionMenu::Choice::None);
    CHECK(menu.focusedId() == "ver-menu-start-over");
    CHECK(menu.handleKey(RemoteKey::Enter, kNow) == ui::DetailVersionMenu::Choice::StartOver);
    CHECK(menu.handleKey(RemoteKey::Up, kNow) == ui::DetailVersionMenu::Choice::None);
    CHECK(menu.handleKey(RemoteKey::Enter, kNow) == ui::DetailVersionMenu::Choice::Resume);
    CHECK(menu.handleKey(RemoteKey::Back, kNow) == ui::DetailVersionMenu::Choice::Cancel);
    CHECK(menu.handleKey(RemoteKey::LongPress, kNow) == ui::DetailVersionMenu::Choice::Cancel);
}

TEST_CASE("Detail versions scroll cleanly past the 5th row and back up to Play") {
    DetailModel model;
    model.itemId = "avatar-2009";
    model.title = "Avatar";
    model.overview = "On the lush alien world of Pandora...";
    model.progressFraction = 0.08f;
    model.resumeLabel = "Resume from 8:17";
    model.resumePositionNs = (8LL * 60 + 17) * 1'000'000'000LL;
    model.preferredVersionId = "v0";
    for (int i = 0; i < 12; ++i) {
        model.versions.push_back(version("v" + std::to_string(i), "Release " + std::to_string(i)));
    }

    const FrameTime t0{};
    DetailScreen screen(model, t0);
    REQUIRE(screen.focusedId() == "detail-play");

    // Scroll all the way down through all 12 rows (crossing the 5-row viewport boundary).
    for (int i = 0; i < 12; ++i) {
        const auto res = screen.handleKey(RemoteKey::Down, t0 + std::chrono::milliseconds(i * 50));
        CHECK(res.kind == DetailScreen::Result::Kind::None);
        CHECK(screen.focusedId() == ui::VersionPicker::rowIdFor("v" + std::to_string(i)));
    }

    // Scroll all the way back up to Play.
    for (int i = 10; i >= 0; --i) {
        const auto res = screen.handleKey(RemoteKey::Up, t0 + std::chrono::milliseconds(1000 + (11 - i) * 50));
        CHECK(res.kind == DetailScreen::Result::Kind::None);
        CHECK(screen.focusedId() == ui::VersionPicker::rowIdFor("v" + std::to_string(i)));
    }
    CHECK(screen.handleKey(RemoteKey::Up, t0 + std::chrono::milliseconds(2000)).kind ==
          DetailScreen::Result::Kind::None);
    CHECK(screen.focusedId() == "detail-play");
}

TEST_CASE("Detail groups versions by quality tier, keeps overridden version in its own slot, and drills in on long press") {
    constexpr std::int64_t kPosNs = 15LL * 60 * 1'000'000'000LL;
    DetailModel model;
    model.itemId = "avatar-grouped";
    model.title = "Avatar";
    model.checkpointNs = kPosNs;
    model.resumeLabel = "Resume from 15:00";
    model.preferredVersionId = "ether:av:override";
    model.versions = {
        version("ether:auto", "Auto · Best available quality"),
        version("ether:av:override", "2160p HDR10 Remux\nAvatar.2009.REPACK.UHD.BluRay.2160p.HEVC.REMUX-FraMeSToR"),
        version("ether:av:override-dup", "2160p HDR10 Remux · Uncached\nAvatar.2009.REPACK.UHD.BluRay.2160p.HEVC.REMUX-FraMeSToR"),
        version("ether:av:dv1", "2160p DV Remux\nAvatar.2009.2160p.UHD.Remux.HEVC.DoVi-playBD"),
        version("ether:av:dv2", "2160p DV Remux\nAvatar.2009.2160p.UHD.BluRay.REMUX.DV.HDR-TRiToN"),
        version("ether:av:hdr1", "2160p HDR10 Remux\nAvatar.2009.2160p.UHD.Blu-ray.REMUX.HDR-CiNEPHiLES"),
        version("ether:av:hdr2", "2160p HDR10 Remux\nAvatar.2009.2160p.UHD.Blu-ray.REMUX.HDR-DENDA"),
        version("ether:av:1080dv", "1080p DV Blu-ray\nAvatar 2009 UHD BluRay 1080p DoVi HDR10 x265-SM737"),
        version("ether:av:1080", "1080p BluRay\nAvatar.2009.1080p.BluRay-DON"),
    };

    DetailScreen screen(model, kNow);
    // Standalone Auto + standalone overridden FraMeSToR slot stay visible at the top.
    REQUIRE(element(screen, ui::VersionPicker::rowIdFor("ether:auto")) != nullptr);
    REQUIRE(element(screen, ui::VersionPicker::rowIdFor("ether:av:override")) != nullptr);
    // Top-level grouped header must not contradict group rows' "Hold OK to browse".
    CHECK(element(screen, "detail-versions-title")->text.find("Hold OK for Start Over") ==
          std::string::npos);
    // Remaining DV Remux & HDR10 Remux releases collapse into grouped slots; singleton 1080p stays direct.
    // The duplicate FraMeSToR copy is suppressed instead of inflating HDR10 Remux to 3 options.
    // "UHD BluRay 1080p" stays in 1080p DV BluRay (singleton), never leaking into 2160p DV BluRay.
    const std::string dvGroupRow = ui::VersionPicker::rowIdFor("version-group:2160p|Dolby Vision|Remux");
    const std::string hdrGroupRow = ui::VersionPicker::rowIdFor("version-group:2160p|HDR10|Remux");
    REQUIRE(element(screen, dvGroupRow) != nullptr);
    CHECK(element(screen, dvGroupRow)->text.find("2 options") != std::string::npos);
    CHECK(element(screen, dvGroupRow)->text.find("playBD") != std::string::npos);
    REQUIRE(element(screen, hdrGroupRow) != nullptr);
    CHECK(element(screen, hdrGroupRow)->text.find("2 options") != std::string::npos);
    CHECK(element(screen, ui::VersionPicker::rowIdFor("version-group:2160p|Dolby Vision|BluRay")) == nullptr);
    REQUIRE(element(screen, ui::VersionPicker::rowIdFor("ether:av:1080dv")) != nullptr);

    // Down: Auto -> overridden FraMeSToR -> DV Remux group.
    REQUIRE(press(screen, RemoteKey::Down).kind == DetailScreen::Result::Kind::None);
    CHECK(screen.focusedId() == ui::VersionPicker::rowIdFor("ether:auto"));
    REQUIRE(press(screen, RemoteKey::Down).kind == DetailScreen::Result::Kind::None);
    CHECK(screen.focusedId() == ui::VersionPicker::rowIdFor("ether:av:override"));
    REQUIRE(press(screen, RemoteKey::Down).kind == DetailScreen::Result::Kind::None);
    CHECK(screen.focusedId() == dvGroupRow);

    // Normal Enter on DV Remux group plays best release (playBD) and resumes via StartAtChapter.
    const auto quickPlay = press(screen, RemoteKey::Enter);
    CHECK(quickPlay.kind == DetailScreen::Result::Kind::Play);
    CHECK(quickPlay.versionId == "ether:av:dv1");
    CHECK(quickPlay.intent == media::PlayIntent::StartAtChapter);
    CHECK(quickPlay.checkpointNs == std::optional<std::int64_t>(kPosNs));

    // Long press on DV Remux group drills into the group (returns None, stays on Detail).
    CHECK(press(screen, RemoteKey::LongPress).kind == DetailScreen::Result::Kind::None);
    CHECK(screen.focusedId() == ui::VersionPicker::rowIdFor("ether:av:dv1"));
    CHECK(element(screen, "detail-versions-title")->text.find("2160p · Dolby Vision · Remux") !=
          std::string::npos);
    CHECK(element(screen, "detail-versions-title")->text.find("Back for groups") !=
          std::string::npos);
    CHECK(element(screen, "detail-versions-title")->text.find("Hold OK for Start Over") !=
          std::string::npos);
    CHECK(element(screen, ui::VersionPicker::rowIdFor("ether:av:dv2")) != nullptr);

    // Long press INSIDE the group opens VersionOptions (Resume / Play from beginning).
    REQUIRE(press(screen, RemoteKey::Down).kind == DetailScreen::Result::Kind::None);
    CHECK(screen.focusedId() == ui::VersionPicker::rowIdFor("ether:av:dv2"));
    const auto opts = press(screen, RemoteKey::LongPress);
    CHECK(opts.kind == DetailScreen::Result::Kind::VersionOptions);
    CHECK(opts.versionId == "ether:av:dv2");
    CHECK(opts.checkpointNs == std::optional<std::int64_t>(kPosNs));

    // Back inside the group returns to the grouped category view focusing the DV Remux group row.
    CHECK(press(screen, RemoteKey::Back).kind == DetailScreen::Result::Kind::None);
    CHECK(screen.focusedId() == dvGroupRow);
}

TEST_CASE("detail screen renders IMDb, Rotten Tomatoes, and MAL rating chips on movies and series") {
    {
        DetailModel movie;
        movie.itemId = "movie:1";
        movie.title = "Spirited Away";
        movie.metadataLine = "2001 · 2h 5m · Animation · PG";
        movie.ratings = {
            {"imdb", "IMDb 8.6", 86},
            {"rt_critic", "RT 96%", 96},
            {"mal", "MAL 8.8", 88},
        };
        DetailScreen screen(movie, kNow);
        const auto* r0 = element(screen, "detail-rating-0");
        const auto* r1 = element(screen, "detail-rating-1");
        const auto* r2 = element(screen, "detail-rating-2");
        REQUIRE(r0 != nullptr);
        REQUIRE(r1 != nullptr);
        REQUIRE(r2 != nullptr);
        CHECK(r0->text == "IMDb 8.6");
        CHECK(r1->text == "RT 96%");
        CHECK(r2->text == "MAL 8.8");
    }

    {
        DetailModel series;
        series.itemId = "series:1";
        series.title = "Frieren";
        series.isSeriesView = true;
        series.metadataLine = "2023 · Animation";
        series.selectedSeasonNumber = 1;
        series.seasons = {{1, "Season 1", 1}};
        ui::DetailEpisodeCard ep;
        ep.id = "ether-episode:e1";
        ep.seasonNumber = 1;
        ep.episodeNumber = 1;
        ep.title = "The Journey's End";
        series.episodes = {ep};
        series.ratings = {
            {"imdb", "IMDb 8.9", 89},
            {"mal", "MAL 9.3", 93},
        };
        DetailScreen screen(series, kNow);
        const auto* r0 = element(screen, "detail-rating-0");
        const auto* r1 = element(screen, "detail-rating-1");
        REQUIRE(r0 != nullptr);
        REQUIRE(r1 != nullptr);
        CHECK(r0->text == "IMDb 8.9");
        CHECK(r1->text == "MAL 9.3");
    }
}

TEST_CASE("episode detail promotes cold focus to Play/Resume and offers All Episodes button") {
    // 1. Cold loading state: only placeholder "Find all versions" row exists.
    DetailModel cold;
    cold.itemId = "ep:psych-5x14";
    cold.title = "The Polarizing Express";
    cold.versions = {
        version("ether:live-versions", "Find all versions · Browse live releases"),
    };
    DetailScreen screen(cold, kNow);
    CHECK(screen.focusedId() == ui::VersionPicker::rowIdFor("ether:live-versions"));

    // 2. Real Detail arrives with versions, Resume, and owning series (Psych S5).
    DetailModel loaded = cold;
    loaded.seriesId = "series:psych";
    loaded.episodeSeasonNumber = 5;
    loaded.checkpointNs = 17'000'000'000LL;
    loaded.resumeLabel = "Resume from 0:17";
    loaded.preferredVersionId = "ether:ep:1080";
    loaded.versions = {
        version("ether:ep:1080", "1080p WEB-DL\nPsych S05E14 1080p"),
        version("ether:ep:720", "720p WEB-DL\nPsych S05E14 720p"),
        version("ether:auto", "Auto · Best available quality"),
        version("ether:live-versions", "Find all versions · Browse live releases"),
    };
    screen.refresh(loaded, kNow);

    // Focus MUST jump to detail-play at the top, never stranded on live-versions at bottom!
    CHECK(screen.focusedId() == "detail-play");
    REQUIRE(element(screen, "detail-all-episodes") != nullptr);
    CHECK(element(screen, "detail-all-episodes")->text == "All Episodes");

    // Right -> Start Over -> Right -> All Episodes -> Enter opens Series on Season 5.
    REQUIRE(press(screen, RemoteKey::Right).kind == DetailScreen::Result::Kind::None);
    CHECK(screen.focusedId() == "detail-start-over");
    REQUIRE(press(screen, RemoteKey::Right).kind == DetailScreen::Result::Kind::None);
    CHECK(screen.focusedId() == "detail-all-episodes");
    const DetailScreen::Result openSeries = press(screen, RemoteKey::Enter);
    CHECK(openSeries.kind == DetailScreen::Result::Kind::OpenSeries);
    CHECK(openSeries.seriesId == "series:psych");
    CHECK(openSeries.seasonNumber == 5);

    // Down from All Episodes drops cleanly to the top version row.
    REQUIRE(press(screen, RemoteKey::Down).kind == DetailScreen::Result::Kind::None);
    CHECK(screen.focusedId() == ui::VersionPicker::rowIdFor("ether:ep:1080"));
}

TEST_CASE("unified series show page puts Play/Resume -> Right -> Versions/Start Over and Down -> Episodes") {
    DetailModel singleSeason;
    singleSeason.itemId = "series:widows-bay";
    singleSeason.title = "Widow's Bay";
    singleSeason.isSeriesView = true;
    singleSeason.selectedSeasonNumber = 1;
    singleSeason.seasons = {{1, "Season 1", 3}};
    singleSeason.primaryEpisodeId = "ether-episode:ep1";
    singleSeason.primaryEpisodeLabel = "Resume S1 · E1";
    singleSeason.primaryEpisodeInProgress = true;
    for (int i = 1; i <= 3; ++i) {
        ui::DetailEpisodeCard ep;
        ep.id = "ether-episode:ep" + std::to_string(i);
        ep.seasonNumber = 1;
        ep.episodeNumber = i;
        ep.title = "Ep " + std::to_string(i);
        ep.inProgress = (i == 1);
        singleSeason.episodes.push_back(std::move(ep));
    }

    DetailScreen screen(singleSeason, kNow);
    CHECK(screen.focusedId() == "detail-play");
    REQUIRE(element(screen, "detail-versions-btn") != nullptr);
    REQUIRE(element(screen, "detail-start-over") != nullptr);

    // Right -> Versions -> Enter opens Versions for primary episode.
    REQUIRE(press(screen, RemoteKey::Right).kind == DetailScreen::Result::Kind::None);
    CHECK(screen.focusedId() == "detail-versions-btn");
    const auto openVer = press(screen, RemoteKey::Enter);
    CHECK(openVer.kind == DetailScreen::Result::Kind::OpenVersions);
    CHECK(openVer.versionId == "ether-episode:ep1");

    // Right -> Start Over -> Enter returns StartOver for primary episode.
    REQUIRE(press(screen, RemoteKey::Right).kind == DetailScreen::Result::Kind::None);
    CHECK(screen.focusedId() == "detail-start-over");
    const auto restart = press(screen, RemoteKey::Enter);
    CHECK(restart.kind == DetailScreen::Result::Kind::StartOver);
    CHECK(restart.versionId == "ether-episode:ep1");

    // Down on a 1-season show jumps straight into the episode shelf (skipping single season pill).
    REQUIRE(press(screen, RemoteKey::Down).kind == DetailScreen::Result::Kind::None);
    CHECK(screen.focusedId() == "detail-ep:ether-episode:ep1");

    // Right -> Ep 2; LongPress opens Versions for Ep 2; Enter plays Ep 2 directly.
    REQUIRE(press(screen, RemoteKey::Right).kind == DetailScreen::Result::Kind::None);
    CHECK(screen.focusedId() == "detail-ep:ether-episode:ep2");
    const auto epVer = press(screen, RemoteKey::LongPress);
    CHECK(epVer.kind == DetailScreen::Result::Kind::OpenVersions);
    CHECK(epVer.versionId == "ether-episode:ep2");
    const auto epPlay = press(screen, RemoteKey::Enter);
    CHECK(epPlay.kind == DetailScreen::Result::Kind::Play);
    CHECK(epPlay.versionId == "ether-episode:ep2");
}
