#include <doctest.h>

#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <optional>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <limits>
#include <memory>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "media/json_store.hpp"
#include "media/library_store.hpp"
#include "platform/shell_runtime.hpp"
#include "ui/detail_screen.hpp"
#include "ui/display_store.hpp"
#include "ui/exit_confirm.hpp"
#include "ui/glyph_atlas.hpp"
#include "ui/home_screen.hpp"
#include "ui/layout.hpp"
#include "ui/search_screen.hpp"
#include "ui/shell.hpp"
#include "ui/shell_paint.hpp"
#include "ui/theme.hpp"

namespace {

using namespace std::chrono_literals;

#ifdef SILO_FIXTURE_DIR
const std::string kFontPath = std::string(SILO_FIXTURE_DIR) + "/DejaVuSans.ttf";
#else
const std::string kFontPath = "tests/fixtures/DejaVuSans.ttf";
#endif

struct ThemeGuard {
    ui::theme::DisplaySettings saved = ui::theme::displaySettings();
    ~ThemeGuard() { ui::theme::setDisplaySettings(saved); }
};

struct FontEngine {
    ui::TextEngine engine;
    FontEngine() {
        engine.setPixelSize(28);
        REQUIRE(engine.setFontFile(kFontPath));
    }
};

struct TempDir {
    std::filesystem::path path;
    TempDir() {
        static int counter = 0;
        path = std::filesystem::temp_directory_path() /
               ("silo-review-type-" + std::to_string(::getpid()) + "-" +
                std::to_string(++counter));
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
        std::filesystem::create_directories(path, ec);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
    std::string file(const std::string& name) const { return (path / name).string(); }
};

ui::Element textElement(std::string id, std::string text, ui::Rect rect, ui::TextStyle style) {
    ui::Element e;
    e.type = ui::ElementType::Label;
    e.id = std::move(id);
    e.text = std::move(text);
    e.rect = rect;
    e.clip = ui::Rect{0, 0, 1920, 1080};
    e.visible = true;
    e.style.text = style;
    return e;
}

std::vector<ui::GlyphQuad> paintQuads(const ui::Element& root, const ui::TextEngine& engine,
                                      std::string_view focused = {}) {
    ui::FramePainter painter;
    ui::PaintContext context;
    context.engine = &engine;
    context.focusedId = focused;
    context.background = ui::theme::surface();
    context.text = ui::theme::textPrimary();
    painter.beginFrame();
    painter.append(root, context);
    const ui::UiFrame frame = painter.finish();
    return std::vector<ui::GlyphQuad>(frame.glyphs.begin(), frame.glyphs.end());
}

ui::HomeCard card(std::string id, std::string title, std::optional<float> progress = std::nullopt,
                  std::string badge = {}) {
    ui::HomeCard c;
    c.id = std::move(id);
    c.title = std::move(title);
    c.progressFraction = progress;
    c.badge = std::move(badge);
    return c;
}

void checkLabelInkIsSeparated(const ui::Element& root, const ui::TextEngine& engine,
                              std::initializer_list<std::string> ids,
                              std::string_view focused = {}) {
    std::vector<std::pair<std::string, ui::Rect>> taken;
    for (const auto& id : ids) {
        CAPTURE(id);
        const auto* node = ui::findElement(root, id);
        REQUIRE(node != nullptr);
        REQUIRE(node->visible);
        REQUIRE_FALSE(node->style.text.hidden);
        // Measure this label with the actual glyph painter and its solved
        // clip, but without recursively attributing its children's ink to it.
        ui::Element label = *node;
        label.children.clear();
        auto occupied = std::optional<ui::Rect>{};
        for (const auto& glyph : paintQuads(label, engine, focused)) {
            const auto ink = ui::intersect(glyph.dest, glyph.clip);
            if (ink.w <= 0 || ink.h <= 0) continue;
            if (!occupied) {
                occupied = ink;
                continue;
            }
            const auto prev = *occupied;
            const int x = std::min(prev.x, ink.x), y = std::min(prev.y, ink.y);
            const int right = std::max(prev.x + prev.w, ink.x + ink.w);
            const int bottom = std::max(prev.y + prev.h, ink.y + ink.h);
            occupied = ui::Rect{x, y, right - x, bottom - y};
        }
        REQUIRE(occupied.has_value()); // an accidentally hidden label cannot pass
        for (const auto& [otherId, bounds] : taken) {
            CAPTURE(otherId);
            const auto overlap = ui::intersect(*occupied, bounds);
            CHECK((overlap.w == 0 || overlap.h == 0));
        }
        taken.emplace_back(id, *occupied);
    }
}

} // namespace

TEST_CASE("TV text fits its own box without losing the visible prefix") {
    ThemeGuard theme;
    ui::theme::setDisplaySettings({});
    FontEngine font;
    constexpr int px = 20;
    auto style = ui::theme::roleStyle(ui::TextRole::Body, px);
    style.ellipsis = false;
    const int advance = font.engine.glyphAdvance(U'W', px);
    auto clipped = textElement("caption", "WWWW", {20, 30, 8 + 2 * advance, 40}, style);
    CHECK(paintQuads(clipped, font.engine).size() == 2);

    style.ellipsis = true;
    style.wrap = true;
    style.maxLines = 2;
    auto wrapped = textElement("synopsis", "WWW\nsecond",
                               {20, 30, 8 + 3 * advance, font.engine.metrics(px).lineHeight},
                               style);
    const auto quads = paintQuads(wrapped, font.engine);
    REQUIRE(!quads.empty());
    const auto* marker = font.engine.glyph(U'\u2026', px);
    REQUIRE(marker);
    CHECK(quads.back().source == ui::Rect{marker->x, marker->y, marker->w, marker->h});
}

TEST_CASE("m4 typography: Large changes glyph dimensions and size buckets keep cached placements") {
    ThemeGuard theme;
    ui::theme::setDisplaySettings({});
    FontEngine font;
    ui::TextEngine& engine = font.engine;

    const int advanceNormal = engine.glyphAdvance(U'S', 28);
    const int advanceLarge = engine.glyphAdvance(U'S', 35);
    CHECK(advanceLarge > advanceNormal);

    ui::Element root;
    root.id = "root";
    root.rect = ui::Rect{0, 0, 1920, 1080};
    root.clip = root.rect;
    root.visible = true;
    root.children.push_back(textElement("sample", "Silo 1080p", ui::Rect{80, 80, 1000, 200},
                                        ui::theme::roleStyle(ui::TextRole::Body, 28)));

    const std::vector<ui::GlyphQuad> normal = paintQuads(root, engine);
    REQUIRE(!normal.empty());
    int normalHeight = 0;
    for (const ui::GlyphQuad& q : normal) normalHeight = std::max(normalHeight, q.dest.h);

    ui::theme::setDisplaySettings({.textSize = ui::theme::TextSizePreset::Large});
    const std::vector<ui::GlyphQuad> large = paintQuads(root, engine);
    REQUIRE(!large.empty());
    int largeHeight = 0;
    for (const ui::GlyphQuad& q : large) largeHeight = std::max(largeHeight, q.dest.h);
    CHECK(largeHeight > normalHeight); // paint resolves the unscaled base size * theme scale

    // Mixed sizes share one atlas; a warm frame rasterizes nothing and swapping
    // sizes never resets the atlas or invalidates the other size's placement.
    ui::theme::setDisplaySettings({}); // normal so the queried sizes match the cache
    ui::Element mixed;
    mixed.id = "mixed";
    mixed.rect = root.rect;
    mixed.clip = root.rect;
    mixed.visible = true;
    mixed.children.push_back(textElement("small", "A small runtime label",
                                         ui::Rect{80, 80, 800, 60},
                                         ui::theme::roleStyle(ui::TextRole::Body, 20)));
    mixed.children.push_back(textElement("big", "Large A title glyph",
                                         ui::Rect{80, 180, 1200, 140},
                                         ui::theme::roleStyle(ui::TextRole::Title, 84)));
    const std::size_t warmBefore = engine.rasterizations();
    const std::vector<ui::GlyphQuad> firstMixed = paintQuads(mixed, engine);
    REQUIRE(!firstMixed.empty());
    CHECK(engine.rasterizations() >= warmBefore);
    const std::size_t warm = engine.rasterizations();
    const std::vector<ui::GlyphQuad> secondMixed = paintQuads(mixed, engine);
    CHECK(secondMixed.size() == firstMixed.size());
    CHECK(engine.rasterizations() == warm); // the size-bucketed atlas answered
    const std::size_t cellsAfter = engine.atlas().size();
    const unsigned revisionAfter = engine.atlas().revision();

    const ui::GlyphCell* cell20 = engine.glyph(U'A', 20);
    const ui::GlyphCell* cell84 = engine.glyph(U'A', 84);
    REQUIRE(cell20 != nullptr);
    REQUIRE(cell84 != nullptr);
    const ui::GlyphCell saved20 = *cell20;
    const ui::GlyphCell saved84 = *cell84;
    // Querying each size in alternation must not clear/recreate the atlas.
    const ui::GlyphCell* re20 = engine.glyph(U'A', 20);
    const ui::GlyphCell* re84 = engine.glyph(U'A', 84);
    REQUIRE(re20 != nullptr);
    REQUIRE(re84 != nullptr);
    CHECK(*re20 == saved20);
    CHECK(*re84 == saved84);
    const bool cellsDiffer = saved20.w != saved84.w || saved20.h != saved84.h ||
                             saved20.advance != saved84.advance;
    CHECK(cellsDiffer);
    CHECK(engine.atlas().size() == cellsAfter);
    CHECK(engine.atlas().revision() == revisionAfter);
}

TEST_CASE("m4 glyph atlas pins frame placements and never evicts a cell used this frame") {
    ui::GlyphAtlas atlas;
    const int face = 0;
    const std::vector<std::uint8_t> px(4, 200);
    const auto key = [&](unsigned glyph) { return ui::GlyphKey{&face, 20, glyph}; };
    REQUIRE(atlas.insert(key(0), 2, 2, 0, 2, 5, px.data(), 2) != nullptr);

    atlas.beginFrame();
    REQUIRE(atlas.find(key(0)) != nullptr); // pinned by this frame
    for (unsigned i = 1; i < (unsigned)ui::GlyphAtlas::kCapacity; ++i) {
        REQUIRE(atlas.insert(key(i), 2, 2, 0, 2, 5, px.data(), 2) != nullptr);
    }
    // Every cell is pinned now: a new glyph is refused rather than overwriting
    // a placement already emitted in this frame.
    CHECK(atlas.insert(key(9999), 2, 2, 0, 2, 5, px.data(), 2) == nullptr);
    CHECK(atlas.find(key(0)) != nullptr);
    atlas.endFrame();
    // Outside a frame the normal LRU reuse resumes.
    CHECK(atlas.insert(key(9999), 2, 2, 0, 2, 5, px.data(), 2) != nullptr);
    CHECK(atlas.size() == (std::size_t)ui::GlyphAtlas::kCapacity);
}

TEST_CASE("m4 typography: per-label measured ellipsis, wrap and own clip") {
    ThemeGuard theme;
    ui::theme::setDisplaySettings({});
    FontEngine font;
    ui::TextEngine& engine = font.engine;

    const std::string longTitle =
        "A Very Long Film Title That Cannot Possibly Fit In This Card Caption Width At All";
    ui::Element root;
    root.id = "root";
    root.rect = ui::Rect{0, 0, 1920, 1080};
    root.clip = root.rect;
    root.visible = true;
    const ui::Rect aRect{100, 100, 220, 44};
    const ui::Rect bRect{360, 100, 220, 44};
    root.children.push_back(textElement("a", longTitle, aRect, ui::theme::roleStyle(ui::TextRole::Caption, 24)));
    root.children.push_back(textElement("b", "B side by side", bRect, ui::theme::roleStyle(ui::TextRole::Caption, 24)));

    const std::vector<ui::GlyphQuad> quads = paintQuads(root, engine);
    REQUIRE(!quads.empty());
    int aQuads = 0, bQuads = 0;
    for (const ui::GlyphQuad& q : quads) {
        CHECK((q.clip == aRect || q.clip == bRect));
        const ui::Rect visible = ui::intersect(q.dest, q.clip);
        REQUIRE(visible.w > 0);
        REQUIRE(visible.h > 0);
        if (q.clip == aRect) {
            ++aQuads;
            CHECK(visible.x >= aRect.x);
            CHECK(visible.x + visible.w <= aRect.x + aRect.w);
            CHECK(visible.y >= aRect.y);
            CHECK(visible.y + visible.h <= aRect.y + aRect.h);
        } else {
            ++bQuads;
            CHECK(visible.x >= bRect.x);
            CHECK(visible.x + visible.w <= bRect.x + bRect.w);
        }
    }
    CHECK(aQuads > 0);
    CHECK(bQuads > 0);
    // Measured ellipsis shortened the run versus the full string.
    const std::string cut = ui::ellipsizeText(engine, longTitle, aRect.w - 2 * 4, 24);
    CHECK(cut.size() < longTitle.size());
    CHECK(cut.substr(cut.size() - 3) == "\xE2\x80\xA6");
    int cutInkGlyphs = 0;
    for (char32_t cp : ui::decodeUtf8(cut)) {
        const ui::GlyphCell* cell = engine.glyph(cp, 24);
        if (cell && cell->w > 0 && cell->h > 0) ++cutInkGlyphs;
    }
    CHECK(cutInkGlyphs == aQuads);
    CHECK(aQuads < (int)ui::decodeUtf8(longTitle).size());

    // Wrapped maxLines label stays inside its own box and uses at most the
    // requested number of lines.
    const std::string paragraph =
        "This is a deliberately long synopsis that must wrap across multiple lines without "
        "spilling into the meta row or the shelf titles below it.";
    const ui::Rect wrapRect{100, 400, 360, 180};
    ui::Element wrapRoot;
    wrapRoot.id = "wrap-root";
    wrapRoot.rect = root.rect;
    wrapRoot.clip = root.rect;
    wrapRoot.visible = true;
    wrapRoot.children.push_back(
        textElement("wrap", paragraph, wrapRect, ui::theme::roleStyle(ui::TextRole::Body, 22, true, 2)));
    const std::vector<ui::GlyphQuad> wrapped = paintQuads(wrapRoot, engine);
    REQUIRE(!wrapped.empty());
    std::vector<int> lineTops;
    for (const ui::GlyphQuad& q : wrapped) {
        CHECK(q.clip == wrapRect);
        const ui::Rect visible = ui::intersect(q.dest, q.clip);
        REQUIRE(visible.w > 0);
        REQUIRE(visible.h > 0);
        CHECK(visible.x >= wrapRect.x);
        CHECK(visible.x + visible.w <= wrapRect.x + wrapRect.w);
        bool known = false;
        for (int top : lineTops)
            if (std::abs(top - visible.y) < 12) known = true;
        if (!known) lineTops.push_back(visible.y);
    }
    CHECK((int)lineTops.size() >= 2);
    CHECK((int)lineTops.size() <= 2);

    ui::Element singleRoot = wrapRoot;
    singleRoot.children[0].style.text.wrap = false;
    singleRoot.children[0].style.text.maxLines = 1;
    const std::vector<ui::GlyphQuad> single = paintQuads(singleRoot, engine);
    CHECK(single.size() < wrapped.size());

    // Software text layers are cropped to the same label clip and do not overlap.
    ui::ShellPaintList list = ui::buildScreenPaintList(
        root, {}, [](std::string_view) { return ui::FocusPose{}; }, ui::theme::surface(),
        ui::TextPaintOptions{&engine});
    REQUIRE(list.textOk);
    REQUIRE(list.textLayers.size() == 2);
    for (const ui::TextLayer& layer : list.textLayers) {
        CHECK(ui::intersect(layer.dest, layer.clip) == layer.dest);
        CHECK(layer.dest.w == layer.coverage.width);
        CHECK(layer.dest.h == layer.coverage.height);
    }
    CHECK(ui::intersect(list.textLayers[0].dest, list.textLayers[1].dest).w == 0);
}

TEST_CASE("m4 contrast: high-contrast focus and bright/slate backgrounds stay readable") {
    ThemeGuard theme;
    ui::theme::setDisplaySettings({});
    CHECK(ui::theme::contrastRatio(ui::theme::textPrimary(), ui::theme::buttonFocused()) >= 4.5);
    CHECK(ui::theme::contrastRatio(ui::theme::textMuted(), ui::theme::surfaceRaised()) >= 4.5);
    // Normal topbar focused is a bright capsule: paint picks dark ink, not white.
    const ui::Rgb normalTopInk =
        ui::theme::readableOn(ui::theme::topBarFocused(), ui::theme::textPrimary());
    CHECK(ui::theme::contrastRatio(normalTopInk, ui::theme::topBarFocused()) >= 4.5);

    ui::theme::setDisplaySettings({.contrast = ui::theme::ContrastPreset::High});
    const ui::Rgb yellow = ui::theme::buttonFocused();
    const ui::Rgb selectedInk = ui::theme::readableOn(yellow, ui::theme::textPrimary());
    CHECK(ui::theme::contrastRatio(selectedInk, yellow) >= 4.5);
    CHECK(selectedInk != ui::theme::textPrimary()); // never white-on-yellow 1.41:1
    CHECK(ui::theme::contrastRatio(selectedInk, yellow) > 10.0);
    CHECK(ui::theme::contrastRatio(ui::theme::topBarFocused(),
                                   ui::theme::readableOn(ui::theme::topBarFocused(),
                                                         ui::theme::textPrimary())) >= 4.5);
    const ui::Rgb bright{255, 255, 255};
    const ui::Rgb brightInk = ui::theme::readableOn(bright, ui::theme::textPrimary());
    CHECK(ui::theme::contrastRatio(brightInk, bright) >= 4.5);
    const ui::Rgb slate{0x24, 0x40, 0x5A};
    CHECK(ui::theme::contrastRatio(
              ui::theme::readableOn(slate, ui::theme::textPrimary()), slate) >= 4.5);

    FontEngine font;
    ui::Element root;
    root.id = "root";
    root.rect = ui::Rect{0, 0, 1920, 1080};
    root.clip = root.rect;
    root.visible = true;
    ui::Element button;
    button.type = ui::ElementType::Button;
    button.id = "focused-control";
    button.text = "Selected";
    button.focusable = true;
    button.rect = ui::Rect{100, 100, 300, 72};
    button.clip = root.rect;
    button.visible = true;
    button.style.text = ui::theme::roleStyle(ui::TextRole::Control, 28);
    root.children.push_back(button);

    ui::FramePainter painter;
    ui::PaintContext context;
    context.engine = &font.engine;
    context.focusedId = "focused-control";
    context.background = ui::theme::surface();
    context.text = ui::theme::textPrimary();
    painter.beginFrame();
    painter.append(root, context);
    const ui::UiFrame frame = painter.finish();
    bool sawFocusedFill = false;
    for (const ui::PaintRect& rect : frame.rectangles)
        if (rect.color == yellow) sawFocusedFill = true;
    REQUIRE(sawFocusedFill);
    REQUIRE(!frame.glyphs.empty());
    for (const ui::GlyphQuad& q : frame.glyphs)
        CHECK(ui::theme::contrastRatio(q.color, yellow) >= 4.5);
}

TEST_CASE("m4 display preferences survive restart and corrupt files stay isolated") {
    ThemeGuard theme;
    ui::theme::setDisplaySettings({});
    TempDir dir;
    const std::string path = dir.file(ui::display_store::kFileName);

    ui::theme::DisplaySettings chosen;
    chosen.textSize = ui::theme::TextSizePreset::Large;
    chosen.contrast = ui::theme::ContrastPreset::High;
    chosen.reducedMotion = true;
    std::string error;
    REQUIRE(ui::display_store::save(path, chosen, error));
    const ui::display_store::Loaded loaded = ui::display_store::load(path);
    REQUIRE(loaded.ok);
    CHECK(loaded.present);
    CHECK(loaded.settings == chosen);

    // Restart: process defaults, then load the durable sidecar.
    ui::theme::setDisplaySettings({});
    const ui::display_store::Loaded restart = ui::display_store::load(path);
    REQUIRE(restart.ok);
    ui::theme::setDisplaySettings(restart.settings);
    CHECK(ui::theme::largeText());
    CHECK(ui::theme::highContrast());
    CHECK(ui::theme::reducedMotion());
    CHECK(ui::theme::typeScale(20) == 25);
    CHECK(ui::theme::motionDurationMs(120) == 0);

    // A corrupt display file falls back to defaults and cannot break the
    // library or preferences sidecars sitting beside it.
    media::LibraryStore library;
    library.recordProgress("title-1", "Title One", "http://host/one.mkv",
                           media::IdentityStrength::Verified, 60'000'000'000LL,
                           3600'000'000'000LL, 1000, "source-1");
    media::TrackPreference pref;
    pref.mediaId = "title-1";
    pref.sourceId = "source-1";
    pref.kind = media::TrackKind::Audio;
    pref.identityStrength = media::IdentityStrength::Verified;
    pref.language = "eng";
    REQUIRE(library.recordPreference(pref));
    REQUIRE(library.save(dir.file("library.json"), error));
    REQUIRE(library.savePreferences(dir.file("preferences.json"), error));

    {
        std::ofstream corrupt(path, std::ios::binary | std::ios::trunc);
        corrupt << "{not valid json";
    }
    const ui::display_store::Loaded bad = ui::display_store::load(path);
    CHECK_FALSE(bad.ok);
    CHECK(bad.settings == ui::theme::DisplaySettings{});
    CHECK_FALSE(bad.error.empty());
    REQUIRE_FALSE(ui::display_store::save(path, chosen, error)); // refuse to clobber evidence
    CHECK_FALSE(error.empty());

    media::LibraryStore reread;
    REQUIRE(reread.load(dir.file("library.json"), error));
    CHECK(reread.size() == 1);
    REQUIRE(reread.loadPreferences(dir.file("preferences.json"), error));
    CHECK(reread.preferences().size() == 1);

    // Unknown/extra keys are isolated too: unknown version is not overwritten;
    // future extra keys on version 1 are ignored (downgrade/upgrade-safe).
    {
        std::ofstream future(path, std::ios::binary | std::ios::trunc);
        future << "{\"version\":99,\"text_size\":\"large\"}";
    }
    CHECK_FALSE(ui::display_store::load(path).ok);
    CHECK_FALSE(ui::display_store::save(path, chosen, error));
    {
        std::ofstream extra(path, std::ios::binary | std::ios::trunc);
        extra << "{\"version\":1,\"text_size\":\"large\",\"contrast\":\"high\","
                 "\"reduce_motion\":true,\"future_key\":42}";
    }
    const ui::display_store::Loaded extras = ui::display_store::load(path);
    REQUIRE(extras.ok);
    CHECK(extras.settings == chosen);
}

TEST_CASE("m4 display preferences persist through the settings route") {
    ThemeGuard theme;
    ui::theme::setDisplaySettings({});
    TempDir dir;
    const std::string path = dir.file(ui::display_store::kFileName);
    const ui::FrameTime t0{};
    platform::ShellRuntime rt(t0);
    rt.setDisplaySettingsPersistence(path);

    auto press = [&](ui::RemoteKey key) {
        std::string error;
        const std::uint64_t id =
            rt.submit(platform::ShellRuntime::CommandOp::Key, key, {}, error);
        REQUIRE(id != 0);
        rt.step(t0);
        CHECK(rt.completion(id).state == platform::ShellRuntime::CommandResult::State::Applied);
    };
    for (int i = 0; i < 8 && rt.focusedId().rfind("topbar-", 0) != 0; ++i) press(ui::RemoteKey::Up);
    REQUIRE(rt.focusedId().rfind("topbar-", 0) == 0);
    for (int i = 0; i < 4 && rt.focusedId() != "topbar-ether"; ++i) press(ui::RemoteKey::Right);
    REQUIRE(rt.focusedId() == "topbar-ether");
    press(ui::RemoteKey::Enter);
    REQUIRE(rt.route() == "ether-settings");
    press(ui::RemoteKey::Down); // token
    press(ui::RemoteKey::Down); // save
    press(ui::RemoteKey::Down); // text size
    REQUIRE(rt.focusedId() == "ether-settings-text-size");
    press(ui::RemoteKey::Enter); // Large
    press(ui::RemoteKey::Right);
    press(ui::RemoteKey::Enter); // High contrast
    press(ui::RemoteKey::Right);
    press(ui::RemoteKey::Enter); // Reduce motion
    press(ui::RemoteKey::Up);    // Save
    REQUIRE(rt.focusedId() == "ether-settings-save");
    press(ui::RemoteKey::Enter);
    CHECK(rt.route() == "home");
    CHECK(ui::theme::largeText());
    CHECK(ui::theme::highContrast());
    CHECK(ui::theme::reducedMotion());

    // Simulated restart reads the sidecar back.
    ui::theme::setDisplaySettings({});
    const ui::display_store::Loaded loaded = ui::display_store::load(path);
    REQUIRE(loaded.ok);
    REQUIRE(loaded.present);
    CHECK(loaded.settings.textSize == ui::theme::TextSizePreset::Large);
    CHECK(loaded.settings.contrast == ui::theme::ContrastPreset::High);
    CHECK(loaded.settings.reducedMotion);
}

TEST_CASE("m4 reduce motion removes lift/zoom across screens, not just Home") {
    ThemeGuard theme;
    ui::theme::setDisplaySettings({.reducedMotion = true});
    const ui::FrameTime t0{};

    ui::FocusAnimator animator;
    animator.retarget("a", t0);
    for (int ms : {0, 60, 200}) {
        const ui::FocusPose pose = animator.pose("a", t0 + std::chrono::milliseconds(ms));
        CHECK(pose.scale == 1.0f);
        CHECK(pose.liftPx == 0.0f);
        CHECK(pose.shadowOffsetPx == 0.0f);
    }

    ui::HomeModel model;
    model.continueWatching = {card("c0", "First"), card("c1", "Second")};
    ui::HomeScreen home(model, t0);
    REQUIRE(home.handleKey(ui::RemoteKey::Right, t0).kind == ui::HomeScreen::Result::Kind::None);
    for (int ms : {0, 60, 200}) {
        const ui::FocusPose pose = home.pose(home.focusedId(), t0 + std::chrono::milliseconds(ms));
        CHECK(pose.scale == 1.0f);
        CHECK(pose.liftPx == 0.0f);
        CHECK(pose.shadowOffsetPx == 0.0f);
    }

    ui::Shell shell(t0);
    REQUIRE(shell.handleKey(ui::RemoteKey::Right, t0));
    CHECK(shell.pose(shell.focusedId(), t0).scale == 1.0f);
    CHECK(shell.pose(shell.focusedId(), t0 + 120ms).scale == 1.0f);

    ui::ExitConfirm exit(t0);
    REQUIRE(exit.handleKey(ui::RemoteKey::Down, t0) == ui::ExitConfirm::Choice::None);
    CHECK(exit.pose(exit.focusedId(), t0).scale == 1.0f);
    CHECK(exit.pose(exit.focusedId(), t0 + 120ms).liftPx == 0.0f);
}

TEST_CASE("m4 no-art Home paints the title once and keeps labels/status from overlapping") {
    ThemeGuard theme;
    ui::theme::setDisplaySettings({});
    FontEngine font;

    ui::HomeModel model;
    model.continueWatching = {
        card("cw0", "An Extremely Long Opening Film Title That Would Otherwise Overrun The Card"),
        card("cw1", "Second Long Title That Should Also Be Ellipsized Inside Its Own Caption Box"),
        card("cw2", "Third Film", 0.5f, "4K"),
    };
    model.etherStatus = "Ether: loaded(2)";
    model.etherSaveStatus = "Ether settings saved";
    ui::HomeScreen screen(model, ui::FrameTime{});
    const ui::Element& root = screen.root();
    const ui::Element* slot = ui::findElement(root, "home-cw-0");
    REQUIRE(slot != nullptr);
    CHECK(slot->style.text.hidden); // no duplicate title over the empty poster
    const ui::Element* badge = ui::findElement(root, "home-cw-2-badge");
    REQUIRE(badge != nullptr);
    const ui::Element* captionTitle0 = ui::findElement(root, "home-cw-0-title");
    const ui::Element* captionTitle1 = ui::findElement(root, "home-cw-1-title");
    REQUIRE(captionTitle0 != nullptr);
    REQUIRE(captionTitle1 != nullptr);
    CHECK(ui::intersect(slot->rect, captionTitle0->rect).h == 0);

    const ui::Element* status = ui::findElement(root, "home-ether-status");
    const ui::Element* saveStatus = ui::findElement(root, "home-ether-save-status");
    const ui::Element* eyebrow = ui::findElement(root, "home-marquee-eyebrow");
    const ui::Element* title = ui::findElement(root, "home-marquee-title");
    const ui::Element* meta = ui::findElement(root, "home-marquee-meta");
    const ui::Element* synopsis = ui::findElement(root, "home-marquee-synopsis");
    REQUIRE(status != nullptr);
    REQUIRE(saveStatus != nullptr);
    REQUIRE(eyebrow != nullptr);
    REQUIRE(title != nullptr);
    REQUIRE(meta != nullptr);
    REQUIRE(synopsis != nullptr);
    CHECK(status->style.text.color == ui::theme::textMuted());
    CHECK(saveStatus->style.text.color == ui::theme::textMuted());
    CHECK(status->style.text.basePx < eyebrow->style.text.basePx);
    CHECK(ui::intersect(status->rect, eyebrow->rect).h == 0);
    CHECK(ui::intersect(status->rect, title->rect).h == 0);
    CHECK(ui::intersect(saveStatus->rect, title->rect).h == 0);
    CHECK(ui::intersect(eyebrow->rect, title->rect).h == 0);
    CHECK(ui::intersect(title->rect, meta->rect).h == 0);
    CHECK(ui::intersect(meta->rect, synopsis->rect).h == 0);
    CHECK(ui::intersect(captionTitle0->rect, captionTitle1->rect).w == 0);

    const ui::PoseSource pose = [&](std::string_view id) { return screen.pose(id, ui::FrameTime{}); };
    ui::FramePainter painter;
    ui::PaintContext context;
    context.engine = &font.engine;
    context.focusedId = screen.focusedId();
    context.pose = &pose;
    context.background = ui::theme::surface();
    context.text = ui::theme::textPrimary();
    painter.beginFrame();
    painter.append(root, context);
    const ui::UiFrame frame = painter.finish();
    REQUIRE(painter.textOk());
    REQUIRE(!frame.glyphs.empty());

    // The empty poster slot has no glyphs; its title appears only in the
    // caption below. Every visible glyph stays inside its own labelled clip and
    // no visible glyph intersects the neighbouring caption title.
    for (const ui::GlyphQuad& q : frame.glyphs) {
        const ui::Rect visible = ui::intersect(q.dest, q.clip);
        REQUIRE(visible.w > 0);
        REQUIRE(visible.h > 0);
        const ui::Rect inSlot = ui::intersect(visible, slot->rect);
        CHECK(inSlot.w * inSlot.h == 0);
        for (const ui::Element* label : {captionTitle0, captionTitle1, eyebrow, title, meta,
                                         synopsis, status, saveStatus}) {
            const ui::Rect clipHit = ui::intersect(q.clip, label->rect);
            CHECK((clipHit == q.clip || clipHit.w * clipHit.h == 0 ||
                   q.clip == ui::Rect{0, 0, 0, 0}));
        }
    }

    // Software paint list uses the same filled surface token for the clear and
    // does not paint a title inside the empty card surface.
    const ui::ShellPaintList list = ui::buildScreenPaintList(
        root, screen.focusedId(), pose, ui::theme::surface(),
        ui::TextPaintOptions{&font.engine});
    REQUIRE(list.textOk);
    REQUIRE(!list.paint.empty());
    CHECK(list.paint.front().rect == ui::Rect{0, 0, 1920, 1080});
    CHECK(list.paint.front().color == ui::theme::surface());
    for (const ui::TextLayer& layer : list.textLayers) {
        const ui::Rect vis = ui::intersect(layer.dest, layer.clip);
        CHECK(vis == layer.dest);
        const ui::Rect inSlot = ui::intersect(layer.dest, slot->rect);
        CHECK(inSlot.w * inSlot.h == 0);
    }
}

TEST_CASE("full editorial labels stay separated through Home, Detail and Versions") {
    ThemeGuard theme;
    FontEngine font;
    const std::string longTitle =
        "The Extraordinary Journey Through the Forgotten Valleys of the Northern Mountains";
    const std::string synopsis =
        "A young cartographer sets out to find the last pass through the mountains. "
        "Her crew must decide which warnings to trust as their old charts fail.";
    for (const bool large : {false, true}) {
        CAPTURE(large);
        ui::theme::setDisplaySettings({
            .textSize = large ? ui::theme::TextSizePreset::Large
                              : ui::theme::TextSizePreset::Normal,
            .contrast = large ? ui::theme::ContrastPreset::High
                              : ui::theme::ContrastPreset::Normal,
            .reducedMotion = large});
        ui::HomeModel home;
        auto first = card("first", longTitle, 0.31f);
        first.overview = synopsis;
        first.positionSeconds = 1800;
        first.durationSeconds = 6000;
        home.continueWatching = {first, card("second", "Further Adventures Beyond the Last City")};
        home.etherStatus = "Ether: offline";
        ui::HomeScreen homeScreen(home, {});
        checkLabelInkIsSeparated(homeScreen.root(), font.engine,
            {"home-ether-status", "home-marquee-eyebrow", "home-marquee-title",
             "home-marquee-meta", "home-marquee-synopsis", "home-cw-0-title",
             "home-cw-0-subtitle", "home-cw-1-title"}, homeScreen.focusedId());

        ui::DetailModel detail;
        detail.title = longTitle;
        detail.overview = synopsis;
        detail.checkpointNs = 1800'000'000'000LL;
        detail.progressFraction = 0.31f;
        detail.versions = {{ui::VersionRow{"v1", "Director's Cut with all opening scenes", true, {}}, {}},
                           {ui::VersionRow{"v2", "Theatrical Cut for international release", true, {}}, {}}};
        detail.preferredVersionId = "v1";
        ui::DetailScreen detailScreen(detail, {});
        checkLabelInkIsSeparated(detailScreen.root(), font.engine,
            {"detail-title", "detail-overview", "detail-resume", "detail-play",
             "detail-start-over", "detail-versions"}, detailScreen.focusedId());
        detailScreen.openVersions({});
        checkLabelInkIsSeparated(detailScreen.root(), font.engine,
            {"detail-versions-title", "detail-title", "versions-back", "versions-count",
             ui::VersionPicker::rowIdFor("v1"), ui::VersionPicker::rowIdFor("v2")},
            detailScreen.focusedId());
    }
}

TEST_CASE("Search keeps the edit caret and newest character visible on a long line") {
    ThemeGuard theme;
    FontEngine font;
    const std::string value = std::string(45, 'a') + "Z";
    for (const bool large : {false, true}) {
        CAPTURE(large);
        ui::theme::setDisplaySettings({.textSize = large ? ui::theme::TextSizePreset::Large
                                                         : ui::theme::TextSizePreset::Normal});
        ui::SearchScreen search({}, {});
        std::string error;
        REQUIRE(search.commitText(value, error));
        REQUIRE(search.query() == value);
        const auto* query = ui::findElement(search.root(), "search-query");
        REQUIRE(query != nullptr);
        const int px = ui::theme::typeScale(query->style.text.basePx);
        REQUIRE(ui::measureTextWidth(font.engine, query->text, px) > query->rect.w);
        const auto glyphs = paintQuads(*query, font.engine);
        for (const auto cp : {U'Z', U'|'}) {
            const auto* glyph = font.engine.glyph(cp, px);
            REQUIRE(glyph != nullptr);
            const ui::Rect source{glyph->x, glyph->y, glyph->w, glyph->h};
            CHECK(std::any_of(glyphs.begin(), glyphs.end(), [&source](const auto& q) {
                return q.source == source && ui::intersect(q.dest, q.clip) == q.dest;
            }));
        }
    }
}

TEST_CASE("m3 home refresh keeps the shelf anchor and 12-card viewport position") {
    ThemeGuard theme;
    ui::theme::setDisplaySettings({});
    ui::HomeModel model;
    for (int i = 0; i < 12; ++i)
        model.continueWatching.push_back(card("stable" + std::to_string(i),
                                              "Title " + std::to_string(i), i == 6 ? 0.25f : 0.5f));
    const ui::FrameTime t0{};
    ui::HomeScreen screen(model, t0);
    for (int i = 0; i < 6; ++i)
        REQUIRE(screen.handleKey(ui::RemoteKey::Right, t0).kind == ui::HomeScreen::Result::Kind::None);
    REQUIRE(screen.focusedId() == "home-cw-6");
    const ui::Element* before = ui::findElement(screen.root(), "home-cw-6");
    REQUIRE(before != nullptr);
    const int xBefore = before->rect.x;
    const ui::Rect rectBefore = before->rect;
    CHECK(xBefore == 1288); // 3rd visible slot after scrolling past the initial viewport
    CHECK(ui::findElement(screen.root(), "home-cw-3") != nullptr);

    // Same set refreshed with changed progress metadata: position unchanged,
    // focused identity and presented target unchanged.
    ui::HomeModel refreshed = model;
    refreshed.continueWatching[6].progressFraction = 0.75f;
    refreshed.continueWatching[6].subtitle = "updated metadata";
    screen.refresh(refreshed, t0 + 100ms);
    CHECK(screen.focusedId() == "home-cw-6");
    const ui::Element* after = ui::findElement(screen.root(), "home-cw-6");
    REQUIRE(after != nullptr);
    CHECK(after->rect == rectBefore);
    CHECK(after->rect.x == xBefore);
    CHECK(ui::findElement(screen.root(), "home-cw-3") != nullptr);
    CHECK(ui::findElement(screen.root(), "home-cw-2") == nullptr);
    CHECK(screen.handleKey(ui::RemoteKey::Enter, t0).id == "stable6");

    // Removing the focused card falls back to the nearest surviving neighbour
    // in prior order and presents that exact target.
    refreshed.continueWatching.erase(refreshed.continueWatching.begin() + 6);
    screen.refresh(refreshed, t0 + 200ms);
    CHECK(screen.focusedId() == "home-cw-6");
    const ui::Element* fallback = ui::findElement(screen.root(), "home-cw-6");
    REQUIRE(fallback != nullptr);
    CHECK(fallback->text == "Title 7");
    CHECK(fallback->rect.w > 0);
    CHECK(fallback->visible);
    CHECK(screen.handleKey(ui::RemoteKey::Enter, t0).id == "stable7");

    // Anchoring by stable ID across a reorder: the first-presented card keeps
    // its window slot rather than the title jumping by index.
    ui::HomeModel reordered = model;
    std::reverse(reordered.continueWatching.begin(), reordered.continueWatching.end());
    screen.refresh(reordered, t0 + 300ms);
    CHECK(screen.handleKey(ui::RemoteKey::Enter, t0).kind == ui::HomeScreen::Result::Kind::Open);
    const std::string target = screen.focusedId();
    CHECK(ui::findElement(screen.root(), target) != nullptr);
    CHECK(ui::findElement(screen.root(), target)->visible);
}
