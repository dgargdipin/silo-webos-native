#include <doctest.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

#include "ui/layout.hpp"
#include "ui/shell.hpp"
#include "ui/shell_paint.hpp"
#include "ui/text_engine.hpp"
#include "ui/text_layout.hpp"

namespace {

#ifdef SILO_FIXTURE_DIR
const std::string kFontPath = std::string(SILO_FIXTURE_DIR) + "/DejaVuSans.ttf";
#else
const std::string kFontPath = "tests/fixtures/DejaVuSans.ttf";
#endif

// One face, one engine: FreeType faces carry mutable glyph state.
struct FontFixture {
    ui::TextEngine engine;
    FontFixture() {
        engine.setPixelSize(20);
        engine.setFontFile(kFontPath);
    }
};

ui::TextEngine& engine20() {
    static FontFixture fixture;
    return fixture.engine;
}

bool hasInk(const ui::CoverageSurface& coverage) {
    for (std::uint8_t px : coverage.pixels)
        if (px != 0) return true;
    return false;
}

int widestRowRun(const ui::CoverageSurface& coverage) {
    int widest = 0;
    for (int y = 0; y < coverage.height; ++y) {
        int run = 0;
        for (int x = 0; x < coverage.width; ++x) {
            run = coverage.at(x, y) != 0 ? run + 1 : 0;
            widest = std::max(widest, run);
        }
    }
    return widest;
}

// FNV-1a over the coverage bytes: the golden for one string at one size.
std::uint64_t coverageHash(const ui::CoverageSurface& coverage) {
    std::uint64_t hash = 1469598103934665603ull;
    for (std::uint8_t px : coverage.pixels) {
        hash ^= px;
        hash *= 1099511628211ull;
    }
    return hash;
}

} // namespace

TEST_CASE("ft text: render is byte-identical across runs") {
    ui::TextEngine& engine = engine20();
    REQUIRE(engine.ready());
    const ui::RenderedText first = engine.renderUtf8("Silo \xE2\x80\xA2 1080p", 400, {});
    const ui::RenderedText second = engine.renderUtf8("Silo \xE2\x80\xA2 1080p", 400, {});
    REQUIRE(first.ok);
    REQUIRE(second.ok);
    CHECK(first.coverage.width == second.coverage.width);
    CHECK(first.coverage.height == second.coverage.height);
    CHECK(first.coverage.stride == second.coverage.stride);
    CHECK(first.coverage.pixels == second.coverage.pixels);
    CHECK(first.lineAdvances == second.lineAdvances);
    CHECK(first.missingGlyphs == second.missingGlyphs);
    CHECK(hasInk(first.coverage));
}

TEST_CASE("ft text: known advances for a fixed string at a fixed size") {
    ui::TextEngine& engine = engine20();
    REQUIRE(engine.ready());
    // DejaVu Sans at 20px/72dpi, whole-pixel advances: monospaced digits, and
    // the sum is what layout and rasterization both use.
    CHECK(engine.glyphAdvance(U'0') == 13);
    CHECK(engine.glyphAdvance(U'i') == 6);
    CHECK(engine.glyphAdvance(U'W') == 20);
    CHECK(engine.glyphAdvance(U' ') == 6);
    CHECK(ui::measureTextWidth(engine, "") == 0);
    CHECK(ui::measureTextWidth(engine, "0123456789") == 10 * 13);
    const ui::TextMetrics m = engine.measureUtf8("Silo");
    REQUIRE(m.width > 0);
    CHECK(m.width == ui::measureTextWidth(engine, "Silo"));
    CHECK(m.ascent > 0);
    CHECK(m.descent > 0);
    CHECK(m.lineHeight >= m.ascent + m.descent);
    CHECK(engine.measureUtf8("one\ntwo\nthree").height == 3 * m.lineHeight);
    // A second line never makes the surface wider than its widest line.
    const ui::RenderedText twoLines = engine.renderUtf8("Silo\nS", 0, {});
    REQUIRE(twoLines.ok);
    CHECK(twoLines.coverage.width == m.width);
    CHECK(twoLines.lineAdvances == std::vector<int>{m.width, engine.glyphAdvance(U'S')});
}

TEST_CASE("ft text: invalid UTF-8 renders U+FFFD, not a dropped glyph") {
    ui::TextEngine& engine = engine20();
    REQUIRE(engine.ready());
    const ui::RenderedText bad = engine.renderUtf8("a\xFF" "b", 0, {});
    const ui::RenderedText good = engine.renderUtf8("a\xEF\xBF\xBD" "b", 0, {});
    REQUIRE(bad.ok);
    REQUIRE(good.ok);
    CHECK(bad.coverage.pixels == good.coverage.pixels);
    CHECK(ui::measureTextWidth(engine, "a\xFF" "b") == ui::measureTextWidth(engine, "a\xEF\xBF\xBD" "b"));
    // A truncated sequence decodes to one U+FFFD per bad byte, still inked.
    const ui::RenderedText truncated = engine.renderUtf8("\xE2\x82", 0, {});
    REQUIRE(truncated.ok);
    CHECK(hasInk(truncated.coverage));
}

TEST_CASE("ft text: a missing font is an explicit failure") {
    ui::TextEngine missing;
    CHECK_FALSE(missing.ready());
    CHECK_FALSE(missing.setFontFile("/nonexistent/DejaVuSans.ttf"));
    CHECK_FALSE(missing.ready());
    CHECK(!missing.error().empty());
    const ui::RenderedText rendered = missing.renderUtf8("Silo", 0, {});
    CHECK_FALSE(rendered.ok); // no silent blank frame
    CHECK(!rendered.error.empty());
    CHECK(rendered.coverage.pixels.empty());

    // A search path with no copy of the face fails as well instead of
    // substituting whatever the host happens to have.
    ui::TextEngine searched;
    CHECK_FALSE(searched.setFontInSearchPath("DejaVuSans.ttf", {"/nonexistent", "/tmp"}));
    CHECK_FALSE(searched.ready());
    CHECK_FALSE(searched.error().empty());

    // And the same face is found through a search path when it is there.
    ui::TextEngine found;
    const std::string dir = kFontPath.substr(0, kFontPath.rfind('/'));
    REQUIRE(found.setFontInSearchPath("DejaVuSans.ttf", {"/nonexistent", dir}));
    CHECK(found.ready());
    CHECK(found.fontPath() == kFontPath);
}

TEST_CASE("ft text: Cyrillic and CJK are drawn or reported, never silently blank") {
    ui::TextEngine& engine = engine20();
    REQUIRE(engine.ready());
    // DejaVu Sans carries Cyrillic.
    const ui::RenderedText cyrillic = engine.renderUtf8("\xD0\x9F\xD1\x80\xD0\xB8\xD0\xB2\xD0\xB5\xD1\x82", 0, {});
    REQUIRE(cyrillic.ok);
    CHECK(cyrillic.missingGlyphs == 0);
    CHECK(hasInk(cyrillic.coverage));

    // CJK is either rendered by the face or reported as missing glyphs; it is
    // never a blank run either way (.notdef boxes stay visible).
    const ui::RenderedText cjk = engine.renderUtf8("\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E", 0, {});
    REQUIRE(cjk.ok);
    CHECK(hasInk(cjk.coverage));
    CHECK((cjk.missingGlyphs == 0 || cjk.missingGlyphs == 3));
}

TEST_CASE("ft text: golden coverage hash for one string at 20px") {
    ui::TextEngine& engine = engine20();
    REQUIRE(engine.ready());
    const ui::RenderedText rendered = engine.renderUtf8("Silo 1080p", 0, {});
    REQUIRE(rendered.ok);
    // Host-pinned: DejaVu Sans 20px at 72dpi through the pinned load flags.
    // A different FreeType rasterizer or font file is a different golden, so
    // this catches a silent face or hinting change rather than a size change.
    CHECK(rendered.coverage.width == 108);
    CHECK(rendered.coverage.height == 24);
    CHECK(coverageHash(rendered.coverage) == 16705172095483991545ull);
}

TEST_CASE("ft text: shell paint exposes coverage layers for GLES") {
    ui::Shell shell{ui::FrameTime{}};
    const ui::FrameTime settled = ui::FrameTime{} + std::chrono::milliseconds(120);
    ui::TextEngine& engine = engine20();
    REQUIRE(engine.ready());

    const ui::ShellPaintList bitmap =
        ui::buildShellPaintList(shell, settled, ui::Rgb{0x12, 0x34, 0x56}, {});
    REQUIRE(bitmap.textOk);
    CHECK(bitmap.textLayers.empty());
    // The bitmap backend is the untouched M2 path.
    CHECK(bitmap.paint == ui::buildShellPaint(shell, settled, ui::Rgb{0x12, 0x34, 0x56}));

    const ui::ShellPaintList painted =
        ui::buildShellPaintList(shell, settled, ui::Rgb{0x12, 0x34, 0x56}, {&engine});
    CHECK(painted.textOk);
    CHECK(painted.textError.empty());
    REQUIRE(!painted.textLayers.empty());
    for (const ui::TextLayer& layer : painted.textLayers) {
        CHECK(layer.coverage.width > 0);
        CHECK(layer.coverage.height > 0);
        CHECK(hasInk(layer.coverage));
        CHECK(layer.dest.w == layer.coverage.width);
        CHECK(layer.dest.h == layer.coverage.height);
        CHECK(ui::intersect(layer.dest, layer.clip) == layer.dest);
    }
    // The software path draws the same coverage as rects.
    CHECK(!painted.paint.empty());
    CHECK(painted.paint.size() > bitmap.paint.size());

    // An unloaded engine is reported, never replaced by the bitmap font.
    ui::TextEngine unloaded;
    const ui::ShellPaintList failed =
        ui::buildShellPaintList(shell, settled, ui::Rgb{0x12, 0x34, 0x56}, {&unloaded});
    CHECK_FALSE(failed.textOk);
    CHECK(!failed.textError.empty());
    CHECK(failed.textLayers.empty());
}
