#include <doctest.h>

#include <algorithm>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

#include "ui/bitmap_font.hpp"
#include "ui/layout.hpp"
#include "ui/text_engine.hpp"
#include "ui/text_layout.hpp"

namespace {

bool nonBlank(const std::uint8_t* rows) {
    for (int row = 0; row < ui::kBitmapGlyphH; ++row)
        if (rows[row] != 0) return true;
    return false;
}

bool contains(const std::vector<char32_t>& cps, char32_t cp) {
    return std::find(cps.begin(), cps.end(), cp) != cps.end();
}

// The replacement box is a single code point of its own.
constexpr char32_t kReplacement = 0xFFFD;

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

} // namespace

TEST_CASE("m3 font: every printable ASCII byte has its own visible glyph") {
    for (std::uint32_t cp = 0x20; cp <= 0x7E; ++cp) {
        CAPTURE(cp);
        const std::uint8_t* rows = ui::bitmapGlyph(cp);
        REQUIRE(rows != nullptr);
        if (cp != 0x20) CHECK(nonBlank(rows)); // space is the only blank glyph
    }
}

TEST_CASE("m3 font: unknown code points render the replacement glyph") {
    const std::uint8_t* replacement = ui::bitmapGlyph(ui::kReplacementCodepoint);
    REQUIRE(replacement != nullptr);
    CHECK(nonBlank(replacement)); // visible, not a hole in the frame
    for (std::uint32_t cp : {0x00u, 0x01u, 0x09u, 0x0Au, 0x7Fu, 0x80u, 0xFFu, 0x10FFFFu}) {
        CAPTURE(cp);
        CHECK(ui::bitmapGlyph(cp) == replacement);
    }
}

TEST_CASE("m3 font: ellipsis glyph is distinct from the replacement glyph") {
    const std::uint8_t* ellipsis = ui::bitmapGlyph(ui::kEllipsisCodepoint);
    REQUIRE(ellipsis != nullptr);
    CHECK(nonBlank(ellipsis));
    CHECK(ellipsis != ui::bitmapGlyph(ui::kReplacementCodepoint));
}

TEST_CASE("m3 text: measure counts code points, not bytes") {
    CHECK(ui::textAdvance(3) == 18);
    CHECK(ui::textLineHeight(3) == 27);
    CHECK(ui::measureTextWidth("", 3) == 0);
    CHECK(ui::measureTextWidth("abc", 3) == 3 * 18);
    CHECK(ui::measureTextWidth("https://a.example/p?x=1", 3) == 23 * 18);
    // One three-byte code point is one advance; an invalid byte is one U+FFFD.
    CHECK(ui::measureTextWidth("\xE2\x82\xAC", 3) == 18);
    CHECK(ui::measureTextWidth("a\xFF" "b", 3) == 3 * 18);
}

TEST_CASE("m3 text: wrapping breaks between words at a pixel width") {
    CHECK(ui::wrapText("", 180, 3).empty());
    CHECK(ui::wrapText("alpha beta gamma", 5 * 18, 3) ==
          std::vector<std::string>{"alpha", "beta", "gamma"});
    CHECK(ui::wrapText("alpha beta", 180, 3) == std::vector<std::string>{"alpha beta"});
    // Greedy: the second word moves down instead of overflowing.
    CHECK(ui::wrapText("ab cd ef", 5 * 18, 3) == std::vector<std::string>{"ab cd", "ef"});
    // A word wider than the line breaks between code points.
    CHECK(ui::wrapText("abcdefgh", 3 * 18, 3) == std::vector<std::string>{"abc", "def", "gh"});
    // Newlines are hard breaks.
    CHECK(ui::wrapText("ab\ncd", 180, 3) == std::vector<std::string>{"ab", "cd"});
    // A width narrower than one glyph keeps the text unwrapped for the painter
    // to clip rather than dropping it.
    CHECK(ui::wrapText("abc", 0, 3) == std::vector<std::string>{"abc"});
}

TEST_CASE("m3 text: ellipsis is a real glyph and stays inside the width") {
    CHECK(ui::ellipsizeText("abc", 3 * 18, 3) == "abc"); // fits: unchanged
    const std::string cut = ui::ellipsizeText("abcdef", 4 * 18, 3);
    CHECK(cut == std::string("abc") + "\xE2\x80\xA6");
    CHECK(ui::measureTextWidth(cut, 3) == 4 * 18);
    CHECK(ui::measureTextWidth(ui::ellipsizeText("abcdef", 4 * 18, 3), 3) <= 4 * 18);
    // Only the ellipsis fits, and nothing at all fits below one glyph.
    CHECK(ui::ellipsizeText("abcdef", 18, 3) == "\xE2\x80\xA6");
    CHECK(ui::ellipsizeText("abcdef", 0, 3).empty());
}

TEST_CASE("m3 text: UTF-8 is decoded and never split mid-sequence") {
    const auto cps = ui::decodeUtf8("a\xE2\x82\xAC" "z");
    REQUIRE(cps.size() == 3);
    CHECK(cps[0] == U'a');
    CHECK(cps[1] == U'\u20AC');
    CHECK(cps[2] == U'z');
    CHECK(!contains(cps, kReplacement));

    const std::string euros = "\xE2\x82\xAC\xE2\x82\xAC\xE2\x82\xAC";
    for (const std::string& line : ui::wrapText(euros, 2 * 18, 3))
        CHECK(!contains(ui::decodeUtf8(line), kReplacement));
    const std::string cut = ui::ellipsizeText(euros, 2 * 18, 3);
    CHECK(cut == std::string("\xE2\x82\xAC") + "\xE2\x80\xA6");
    CHECK(!contains(ui::decodeUtf8(cut), kReplacement));
}

TEST_CASE("m3 text: invalid UTF-8 substitutes U+FFFD") {
    CHECK(ui::decodeUtf8("\xFF") == std::vector<char32_t>{kReplacement});
    const auto stray = ui::decodeUtf8("a\x80" "b");
    REQUIRE(stray.size() == 3);
    CHECK(stray[0] == U'a');
    CHECK(stray[1] == kReplacement);
    CHECK(stray[2] == U'b');
    // Truncated, overlong and surrogate sequences never yield a split glyph.
    for (const char* bad : {"\xE2\x82", "\xC0\xAF", "\xED\xA0\x80"}) {
        const auto cps = ui::decodeUtf8(bad);
        REQUIRE(!cps.empty());
        for (char32_t cp : cps) CHECK(cp == kReplacement);
    }
    CHECK(ui::wrapText("\xE2\x82", 180, 3) ==
          std::vector<std::string>{"\xEF\xBF\xBD\xEF\xBF\xBD"});
}

TEST_CASE("m3 text: glyph runs are clipped safely") {
    const ui::Rect clip{0, 0, 40, 40};
    const auto runs = ui::textRunRects("HHO", 0, 0, 3, clip);
    REQUIRE(!runs.empty());
    for (const ui::Rect& r : runs) {
        CHECK(r.w > 0);
        CHECK(r.h > 0);
        CHECK(ui::intersect(r, clip) == r); // never outside the clip
    }
    CHECK(ui::textRunRects("HH", 0, 0, 3, ui::Rect{0, 0, 10, 30}).size() < runs.size());
    CHECK(ui::textRunRects("HH", 0, 0, 3, ui::Rect{100, 100, 40, 40}).empty());
    CHECK(ui::textRunRects("HH", 0, 0, 3, ui::Rect{0, 0, 0, 0}).empty());
}

TEST_CASE("m3 text: runs start at the origin and advance per code point") {
    const ui::Rect clip{0, 0, 200, 200};
    const auto one = ui::textRunRects("l", 10, 20, 1, clip);
    REQUIRE(!one.empty());
    // 'l' has ink on its first row from column 1, so the top run sits there.
    CHECK(one.front() == ui::Rect{11, 20, 2, 1});
    const auto two = ui::textRunRects("ll", 10, 20, 1, clip);
    CHECK(two.size() == 2 * one.size());
    // An unknown byte still paints: the replacement glyph occupies its cell.
    CHECK(ui::textRunRects("\xFF", 0, 0, 1, clip) ==
          ui::textRunRects("\xEF\xBF\xBD", 0, 0, 1, clip));
    // Newline moves the pen down one line height and back to the start.
    const auto lines = ui::textRunRects("i\ni", 0, 0, 3, clip);
    REQUIRE(!lines.empty());
    int secondLineTop = std::numeric_limits<int>::max();
    for (const ui::Rect& r : lines)
        if (r.y >= ui::textLineHeight(3)) secondLineTop = std::min(secondLineTop, r.y);
    CHECK(secondLineTop == ui::textLineHeight(3));
}

TEST_CASE("ft layout: wrapping breaks at spaces inside the width") {
    ui::TextEngine& engine = engine20();
    REQUIRE(engine.ready());
    const std::string text = "alpha beta gamma";
    const int widestWord = ui::measureTextWidth(engine, "gamma");
    const auto lines = ui::wrapText(engine, text, widestWord);
    CHECK(lines == std::vector<std::string>{"alpha", "beta", "gamma"});
    for (const std::string& line : lines)
        CHECK(ui::measureTextWidth(engine, line) <= widestWord);
    // A word wider than the line breaks between code points, never inside one.
    const auto squeezed = ui::wrapText(engine, "gamma", ui::measureTextWidth(engine, "gam"));
    REQUIRE(squeezed.size() == 2);
    CHECK(squeezed[0] + squeezed[1] == "gamma");
    // A width that fits one more word keeps them on one line.
    CHECK(ui::wrapText(engine, "alpha beta", ui::measureTextWidth(engine, "alpha beta")) ==
          std::vector<std::string>{"alpha beta"});
    // Zero width means "do not wrap": clipping stays the painter's decision.
    CHECK(ui::wrapText(engine, text, 0) == std::vector<std::string>{text});
    // The renderer applies the same breaks.
    const ui::RenderedText rendered =
        engine.renderUtf8(text, widestWord, ui::RenderFlags{true, false});
    REQUIRE(rendered.ok);
    CHECK(rendered.lineAdvances.size() == 3);
    CHECK(rendered.coverage.height == 3 * engine.measureUtf8("a").lineHeight);
}

TEST_CASE("ft layout: ellipsis fits inside the width") {
    ui::TextEngine& engine = engine20();
    REQUIRE(engine.ready());
    const std::string text = "https://example.com/very/long/path.mkv";
    const int budget = ui::measureTextWidth(engine, "https://ex");
    const std::string cut = ui::ellipsizeText(engine, text, budget);
    REQUIRE(cut.size() < text.size());
    CHECK(cut.substr(cut.size() - 3) == "\xE2\x80\xA6");
    CHECK(ui::measureTextWidth(engine, cut) <= budget);
    // Text that fits is returned unchanged; nothing fits below one ellipsis.
    CHECK(ui::ellipsizeText(engine, "short", budget) == "short");
    CHECK(ui::ellipsizeText(engine, text, engine.glyphAdvance(ui::kEllipsisCodepoint) - 1).empty());
    // The renderer keeps overflowing lines inside maxWidth too.
    const ui::RenderedText rendered =
        engine.renderUtf8(text, budget, ui::RenderFlags{false, true});
    REQUIRE(rendered.ok);
    CHECK(rendered.coverage.width <= budget);
    CHECK(rendered.coverage.width == ui::measureTextWidth(engine, cut));
}
