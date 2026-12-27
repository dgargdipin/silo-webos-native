#include <doctest.h>

#ifdef SILO_HAVE_LIBASS

#include <cstdio>
#include <fstream>
#include <string>
#include <vector>

#include "player/subtitle_compositor.hpp"

#ifndef SILO_FIXTURE_DIR
#define SILO_FIXTURE_DIR "tests/fixtures"
#endif

namespace {

constexpr int kWidth = 640;
constexpr int kHeight = 360;

std::string fixturePath(const std::string& name) {
    return std::string(SILO_FIXTURE_DIR) + "/" + name;
}

std::string readFixture(const std::string& name) {
    std::ifstream file(fixturePath(name), std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
}

std::string assHeader(const std::string& fontFamily) {
    return "[Script Info]\nScriptType: v4.00+\nPlayResX: 640\nPlayResY: 360\n\n"
           "[V4+ Styles]\nFormat: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, "
           "OutlineColour, BackColour, Bold, Italic, Underline, StrikeOut, ScaleX, ScaleY, "
           "Spacing, Angle, BorderStyle, Outline, Shadow, Alignment, MarginL, MarginR, MarginV, "
           "Encoding\n"
           "Style: Default," +
           fontFamily +
           ",32,&H00FFFFFF,&H0000FFFF,&H00000000,&H80000000,0,0,0,0,100,100,0,0,1,2,0,2,10,10,20,1\n"
           "\n[Events]\nFormat: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, "
           "Text\n";
}

// A compositor rendering with the face the build ships, the way the device
// resolves an embedded/subtitle font.
struct Fixture {
    player::SubtitleCompositor compositor;
    player::SubtitleError error = player::SubtitleError::None;
    std::string detail;

    explicit Fixture(const std::string& header,
                     player::SubtitleCompositor::Config config = openConfig()) {
        REQUIRE(compositor.open(config, error, detail));
        compositor.addFont("DejaVuSans.ttf", readFixture("DejaVuSans.ttf"));
        std::vector<uint8_t> script(header.begin(), header.end());
        REQUIRE(compositor.processCodecPrivate(script, error, detail));
    }

    static player::SubtitleCompositor::Config openConfig() {
        player::SubtitleCompositor::Config config;
        config.canvasWidth = kWidth;
        config.canvasHeight = kHeight;
        config.sourceWidth = kWidth;
        config.sourceHeight = kHeight;
        config.defaultFontFamily = "DejaVu Sans";
        return config;
    }
};

// Alpha coverage of a composed frame: proves the cue actually rasterised
// instead of only reporting a rectangle.
int opaquePixels(const player::SubtitleFrame& frame) {
    int count = 0;
    for (size_t i = 3; i < frame.rgba.size(); i += 4)
        if (frame.rgba[i] > 0) ++count;
    return count;
}

// Pixels wearing the style's yellow secondary colour (karaoke not yet sung).
int karaokeSecondaryPixels(const player::SubtitleFrame& frame) {
    int count = 0;
    for (size_t i = 0; i + 3 < frame.rgba.size(); i += 4)
        if (frame.rgba[i + 3] > 0 && frame.rgba[i] > 200 && frame.rgba[i + 1] > 200 &&
            frame.rgba[i + 2] < 60)
            ++count;
    return count;
}

const uint8_t* pixelAt(const player::SubtitleFrame& frame, int x, int y) {
    const int localX = x - frame.x;
    const int localY = y - frame.y;
    if (localX < 0 || localY < 0 || localX >= frame.width || localY >= frame.height) return nullptr;
    return frame.rgba.data() + ((size_t)localY * frame.width + localX) * 4u;
}

player::SubtitleBitmapRect solidRect(int x, int y, int w, int h, uint8_t r, uint8_t g, uint8_t b,
                                    int64_t startMs, int64_t durationMs) {
    player::SubtitleBitmapRect rect;
    rect.x = x;
    rect.y = y;
    rect.w = w;
    rect.h = h;
    rect.startMs = startMs;
    rect.durationMs = durationMs;
    rect.rgba.assign((size_t)w * h * 4u, 0);
    for (size_t i = 0; i < (size_t)w * h; ++i) {
        rect.rgba[i * 4 + 0] = r;
        rect.rgba[i * 4 + 1] = g;
        rect.rgba[i * 4 + 2] = b;
        rect.rgba[i * 4 + 3] = 255;
    }
    return rect;
}

} // namespace

TEST_CASE("subtitle compositor: styled ass top and bottom cues produce different regions") {
    Fixture fixture(assHeader("DejaVu Sans"));
    // Bottom cue 0-2 s, {\an8} top cue 4-6 s: the position comes from the
    // script's own alignment tag, not from a placement this code invents.
    player::SubtitleTextChunk bottom{"0,0,Default,,0,0,0,,BOTTOMCUE", 0, 2000};
    player::SubtitleTextChunk top{"1,0,Default,,0,0,0,,{\\an8}TOPCUE", 4000, 2000};
    REQUIRE(fixture.compositor.addTextChunk(bottom, fixture.error, fixture.detail));
    REQUIRE(fixture.compositor.addTextChunk(top, fixture.error, fixture.detail));

    CHECK(fixture.compositor.controls().delayMs == 0);
    CHECK(fixture.compositor.authoredStyle());
    const player::SubtitleFrame bottomFrame = fixture.compositor.render(1000000000);
    const player::SubtitleFrame topFrame = fixture.compositor.render(5000000000);

    CHECK(bottomFrame.visible);
    CHECK(topFrame.visible);
    CHECK(bottomFrame.width > 0);
    CHECK(topFrame.width > 0);
    // Different regions: the bottom cue lives in the lower half, the {\an8} cue
    // in the upper half. A single fixed placement could not produce both.
    CHECK(bottomFrame.y > kHeight / 2);
    CHECK(topFrame.y < kHeight / 2);
    CHECK(bottomFrame.y != topFrame.y);
    CHECK(opaquePixels(bottomFrame) > 0);
    CHECK(opaquePixels(topFrame) > 0);
    // The reported cue span is the cue that produced the picture.
    CHECK(bottomFrame.cueStartMs == 0);
    CHECK(bottomFrame.cueEndMs == 2000);
    CHECK(topFrame.cueStartMs == 4000);
    CHECK(topFrame.cueEndMs == 6000);
    // Nothing is visible between the two cues.
    const player::SubtitleFrame gap = fixture.compositor.render(3000000000);
    CHECK_FALSE(gap.visible);
    CHECK(gap.rgba.empty());
}

TEST_CASE("subtitle compositor: karaoke changes with presentation time") {
    Fixture fixture(assHeader("DejaVu Sans"));
    // Two syllables of 50 cs each: the sung half switches to the style's
    // primary colour while the unsung half stays secondary.
    player::SubtitleTextChunk cue{"0,0,Default,,0,0,0,,{\\k50}FIRST{\\k50}SECOND", 0, 4000};
    REQUIRE(fixture.compositor.addTextChunk(cue, fixture.error, fixture.detail));

    // Before the first syllable is due, the whole line still wears the style's
    // secondary colour; once both syllables are sung it is the primary colour.
    const player::SubtitleFrame early = fixture.compositor.render(100000000);
    const player::SubtitleFrame late = fixture.compositor.render(1600000000);
    CHECK(early.visible);
    CHECK(late.visible);
    CHECK(early.renderSerial < late.renderSerial);
    CHECK(karaokeSecondaryPixels(early) > 0);
    CHECK(karaokeSecondaryPixels(late) == 0);
    // Karaoke timing is libass's: the same cue paints differently as it plays.
    CHECK(early.rgba != late.rgba);
    CHECK(opaquePixels(early) > 0);
    CHECK(opaquePixels(late) > 0);
}

TEST_CASE("subtitle compositor: multiple bitmap rectangles composite correctly") {
    player::SubtitleCompositor compositor;
    player::SubtitleError error = player::SubtitleError::None;
    std::string detail;
    REQUIRE(compositor.open(Fixture::openConfig(), error, detail));

    // Two rectangles of one display set, far apart, in different colours.
    REQUIRE(compositor.addBitmapCue(solidRect(10, 10, 20, 10, 0, 255, 0, 1000, 2000), error, detail));
    REQUIRE(compositor.addBitmapCue(solidRect(100, 50, 20, 10, 0, 0, 255, 1000, 2000), error, detail));

    const player::SubtitleFrame frame = compositor.render(1500000000);
    REQUIRE(frame.visible);
    // The composed canvas is the union of both rects, not one of them.
    CHECK(frame.x == 10);
    CHECK(frame.y == 10);
    CHECK(frame.width == 110);
    CHECK(frame.height == 50);

    const uint8_t* first = pixelAt(frame, 15, 15);
    REQUIRE(first != nullptr);
    CHECK(first[0] == 0);
    CHECK(first[1] == 255);
    CHECK(first[2] == 0);
    CHECK(first[3] == 255);

    const uint8_t* second = pixelAt(frame, 105, 55);
    REQUIRE(second != nullptr);
    CHECK(second[0] == 0);
    CHECK(second[1] == 0);
    CHECK(second[2] == 255);
    CHECK(second[3] == 255);

    // Between the two rectangles nothing was painted: the composite is a
    // blend of the layers, not a filled bounding box.
    const uint8_t* gap = pixelAt(frame, 60, 30);
    REQUIRE(gap != nullptr);
    CHECK(gap[3] == 0);

    // Outside the cue window the overlay is empty.
    const player::SubtitleFrame after = compositor.render(4000000000);
    CHECK_FALSE(after.visible);
}

TEST_CASE("subtitle compositor: flushes every cue of the previous identity") {
    Fixture fixture(assHeader("DejaVu Sans"));
    player::SubtitleTextChunk cue{"0,0,Default,,0,0,0,,STALECUE", 0, 6000};
    REQUIRE(fixture.compositor.addTextChunk(cue, fixture.error, fixture.detail));
    REQUIRE(fixture.compositor.render(1000000000).visible);

    fixture.compositor.flush();
    // Seek/selection: the cue is gone before the next picture, and the overlay
    // is reported as cleared rather than showing the old cue.
    const player::SubtitleFrame cleared = fixture.compositor.render(1000000000);
    CHECK_FALSE(cleared.visible);
    CHECK(cleared.rgba.empty());
}

TEST_CASE("subtitle compositor: oversized or malformed input is a classified error") {
    Fixture fixture(assHeader("DejaVu Sans"));
    player::SubtitleError error = player::SubtitleError::None;
    std::string detail;

    // A cue beyond the bound is refused as oversized, not truncated.
    std::string huge(70u * 1024u, 'x');
    player::SubtitleTextChunk oversized{"0,0,Default,,0,0,0,," + huge, 0, 1000};
    CHECK_FALSE(fixture.compositor.addTextChunk(oversized, error, detail));
    CHECK(error == player::SubtitleError::Oversized);
    CHECK_FALSE(detail.empty());

    // A cue with impossible timing is malformed.
    player::SubtitleTextChunk negative{"0,0,Default,,0,0,0,,CUE", -5, 1000};
    CHECK_FALSE(fixture.compositor.addTextChunk(negative, error, detail));
    CHECK(error == player::SubtitleError::Malformed);

    // A header libass would silently ignore is refused as malformed instead.
    std::string notAHeader = "1\n00:00:01,000 --> 00:00:02,000\nhello\n";
    std::vector<uint8_t> bytes(notAHeader.begin(), notAHeader.end());
    CHECK_FALSE(fixture.compositor.processCodecPrivate(bytes, error, detail));
    CHECK(error == player::SubtitleError::Malformed);

    // A bitmap whose payload does not match its dimensions is malformed.
    player::SubtitleBitmapRect broken;
    broken.x = 0;
    broken.y = 0;
    broken.w = 4;
    broken.h = 4;
    broken.rgba.assign(3, 0);
    CHECK_FALSE(fixture.compositor.addBitmapCue(broken, error, detail));
    CHECK(error == player::SubtitleError::Malformed);

    // A bitmap larger than the canvas can carry is oversized.
    player::SubtitleBitmapRect tooBig = solidRect(0, 0, 4, 4, 255, 255, 255, 0, 1000);
    tooBig.w = kWidth * 8;
    tooBig.h = kHeight * 8;
    tooBig.rgba.assign((size_t)tooBig.w * tooBig.h * 4u, 255);
    CHECK_FALSE(fixture.compositor.addBitmapCue(tooBig, error, detail));
    CHECK(error == player::SubtitleError::Oversized);
}

TEST_CASE("subtitle compositor: the bundled face is registered with libass") {
    // The device has no fontconfig, so the renderer is configured with no system
    // provider: only a face handed to the library can draw a glyph. The same
    // script with and without that face is what proves the registration is what
    // draws the cue, and that its absence is reported instead of silent.
    const std::string header = assHeader("DejaVu Sans");
    std::vector<uint8_t> script(header.begin(), header.end());
    const player::SubtitleTextChunk cue{"0,0,Default,,0,0,0,,FACECUE", 0, 2000};
    player::SubtitleError error = player::SubtitleError::None;
    std::string detail;

    player::SubtitleCompositor withoutFace;
    REQUIRE(withoutFace.open(Fixture::openConfig(), error, detail));
    REQUIRE(withoutFace.processCodecPrivate(script, error, detail));
    REQUIRE(withoutFace.addTextChunk(cue, error, detail));
    const player::SubtitleFrame drawn = withoutFace.render(1000000000);
    CHECK_FALSE(drawn.visible);
    CHECK(drawn.renderSerial == 0);
    CHECK(withoutFace.fontFailed());

    player::SubtitleCompositor withFace;
    REQUIRE(withFace.open(Fixture::openConfig(), error, detail));
    withFace.addFont("DejaVuSans.ttf", readFixture("DejaVuSans.ttf"));
    REQUIRE(withFace.processCodecPrivate(script, error, detail));
    REQUIRE(withFace.addTextChunk(cue, error, detail));
    const player::SubtitleFrame composed = withFace.render(1000000000);
    REQUIRE(composed.visible);
    CHECK(opaquePixels(composed) > 0);
    CHECK_FALSE(withFace.fontFailed());
}

TEST_CASE("subtitle compositor: the render serial advances only for an active cue") {
    Fixture fixture(assHeader("DejaVu Sans"));
    player::SubtitleTextChunk cue{"0,0,Default,,0,0,0,,ONECUE", 0, 2000};
    REQUIRE(fixture.compositor.addTextChunk(cue, fixture.error, fixture.detail));

    const player::SubtitleFrame active = fixture.compositor.render(1000000000);
    REQUIRE(active.visible);
    REQUIRE(active.renderSerial > 0);
    const uint64_t composed = active.renderSerial;

    // Between cues nothing is drawn, and asking again is not evidence that it
    // was: the serial stays where the last composed picture left it.
    for (const int64_t ns : {2500000000LL, 3000000000LL, 5000000000LL}) {
        const player::SubtitleFrame idle = fixture.compositor.render(ns);
        CHECK_FALSE(idle.visible);
        CHECK(idle.rgba.empty());
        CHECK(idle.cueStartMs == 0);
        CHECK(idle.cueEndMs == 0);
        CHECK(idle.renderSerial == composed);
    }

    // A picture composed for the cue does move it.
    const player::SubtitleFrame again = fixture.compositor.render(1500000000);
    REQUIRE(again.visible);
    CHECK(again.renderSerial > composed);

    // Which cue the compositor considers in progress is its own fact, so a
    // render that draws nothing beside a due cue is distinguishable from a
    // presentation no cue covers.
    CHECK(fixture.compositor.activeCues(1000000000) == 1);
    CHECK(fixture.compositor.activeCues(2500000000) == 0);
    CHECK(fixture.compositor.activeCues(2000000000) == 0); // end is exclusive
}


TEST_CASE("subtitle compositor: a downscaled bitmap cue keeps its last word") {
    // The bitmap is authored on a canvas twice the video's: position, extent and
    // pixels all have to be scaled, or the cue is placed short and its right half
    // (its final word) is cut off by the frame edge.
    player::SubtitleCompositor compositor;
    player::SubtitleError error = player::SubtitleError::None;
    std::string detail;
    player::SubtitleCompositor::Config config;
    config.canvasWidth = 320;
    config.canvasHeight = 180;
    config.sourceWidth = 640;
    config.sourceHeight = 360;
    REQUIRE(compositor.open(config, error, detail));

    // 200x60 at (400, 300) on the 640x360 canvas: the fixture's "two words", the
    // first 180 columns green and the last 20 red.
    player::SubtitleBitmapRect cue;
    cue.x = 400;
    cue.y = 300;
    cue.w = 200;
    cue.h = 60;
    cue.startMs = 0;
    cue.durationMs = 2000;
    cue.rgba.assign((size_t)cue.w * cue.h * 4u, 0);
    for (int y = 0; y < cue.h; ++y) {
        for (int x = 0; x < cue.w; ++x) {
            uint8_t* px = cue.rgba.data() + ((size_t)y * cue.w + x) * 4u;
            px[0] = x < cue.w - 20 ? 0 : 255;
            px[1] = x < cue.w - 20 ? 255 : 0;
            px[2] = 0;
            px[3] = 255;
        }
    }
    REQUIRE(compositor.addBitmapCue(cue, error, detail));

    const player::SubtitleFrame frame = compositor.render(500000000);
    REQUIRE(frame.visible);
    // Position and extent are the source rect scaled by the canvas ratio.
    CHECK(frame.x == 200);
    CHECK(frame.y == 150);
    CHECK(frame.width == 100);
    CHECK(frame.height == 30);
    CHECK(frame.x + frame.width <= config.canvasWidth);
    CHECK(frame.y + frame.height <= config.canvasHeight);
    // The final word (the red tail) is inside the composed frame, at its right
    // edge, instead of being cut off past the canvas.
    const uint8_t* tail = pixelAt(frame, frame.x + frame.width - 1, frame.y + frame.height / 2);
    REQUIRE(tail != nullptr);
    CHECK(tail[3] == 255);
    CHECK(tail[0] > 200);  // red
    CHECK(tail[1] < 60);
    const uint8_t* head = pixelAt(frame, frame.x + 5, frame.y + frame.height / 2);
    REQUIRE(head != nullptr);
    CHECK(head[1] > 200); // green
    CHECK(head[0] < 60);
}

TEST_CASE("subtitle compositor: the subtitle canvas is the display, not the video") {
    // A cue is authored on the video's own 320x180 canvas and the canvas is the
    // 1920x1080 panel: position and extent are mapped source -> canvas and the
    // canvas is drawn 1:1, so a cue covering the video covers the display and a
    // quarter-canvas cue lands on the display's quarter.
    player::SubtitleCompositor compositor;
    player::SubtitleError error = player::SubtitleError::None;
    std::string detail;
    player::SubtitleCompositor::Config config;
    config.canvasWidth = 1920;
    config.canvasHeight = 1080;
    config.sourceWidth = 320;
    config.sourceHeight = 180;
    REQUIRE(compositor.open(config, error, detail));
    REQUIRE(compositor.addBitmapCue(solidRect(0, 0, 320, 180, 255, 255, 255, 0, 1000), error,
                                    detail));
    REQUIRE(compositor.addBitmapCue(solidRect(80, 45, 160, 90, 255, 255, 255, 1000, 1000),
                                    error, detail));

    const player::SubtitleFrame whole = compositor.render(500000000);
    REQUIRE(whole.visible);
    CHECK(whole.x == 0);
    CHECK(whole.y == 0);
    CHECK(whole.width == 1920);
    CHECK(whole.height == 1080);

    const player::SubtitleFrame quarter = compositor.render(1500000000);
    REQUIRE(quarter.visible);
    CHECK(quarter.x == 480);
    CHECK(quarter.y == 270);
    CHECK(quarter.width == 960);
    CHECK(quarter.height == 540);
}

TEST_CASE("subtitle compositor: a cue is positioned for the display canvas") {
    // The device case: a 320x180 video on a 1920x1080 panel. libass lays the cue
    // out against the display, so a bottom-centred line lands in the lower half
    // at a readable size instead of tiny in the top-left corner.
    constexpr int kDisplayWidth = 1920;
    constexpr int kDisplayHeight = 1080;
    player::SubtitleCompositor::Config display = Fixture::openConfig();
    display.canvasWidth = kDisplayWidth;
    display.canvasHeight = kDisplayHeight;
    display.sourceWidth = 320;
    display.sourceHeight = 180;
    Fixture fixture(assHeader("DejaVu Sans"), display);
    player::SubtitleTextChunk cue{"0,0,Default,,0,0,0,,CUE 4 at 18.5s", 0, 2000};
    REQUIRE(fixture.compositor.addTextChunk(cue, fixture.error, fixture.detail));

    const player::SubtitleFrame frame = fixture.compositor.render(1000000000);
    REQUIRE(frame.visible);
    CHECK(opaquePixels(frame) > 0);
    // The vertical centre of the composed box sits below the panel's midline:
    // the cue is positioned for the display canvas, not for the 320x180 video.
    CHECK(frame.y + frame.height / 2 > kDisplayHeight / 2);
    // Bottom margin of the built-in style, scaled with the canvas instead of
    // being measured in video pixels.
    CHECK(frame.y + frame.height > kDisplayHeight * 8 / 10);
    CHECK(frame.y + frame.height <= kDisplayHeight);
    // A readable fraction of the panel, and centred on it.
    CHECK(frame.width > kDisplayWidth / 10);
    CHECK(frame.x < kDisplayWidth / 2);
    CHECK(frame.x + frame.width > kDisplayWidth / 2);
    // The composite buffer is the cue's bounding box, not the frame.
    CHECK(frame.width < kDisplayWidth);
    CHECK(frame.height < kDisplayHeight / 2);
    CHECK(frame.width * frame.height < kDisplayWidth * kDisplayHeight / 4);
}


TEST_CASE("subtitle compositor: positive delay displays plain and bitmap cues later") {
    const std::string header = assHeader("DejaVu Sans");
    (void)header;
    player::SubtitleCompositor text;
    player::SubtitleError error = player::SubtitleError::None;
    std::string detail;
    REQUIRE(text.open(Fixture::openConfig(), error, detail));
    text.addFont("DejaVuSans.ttf", readFixture("DejaVuSans.ttf"));
    player::SubtitleTextChunk cue{"0,0,Default,,0,0,0,,DELAYCUE", 1000, 1000};
    REQUIRE(text.addTextChunk(cue, error, detail));
    REQUIRE(text.render(1000000000).visible);
    player::SubtitleControls controls;
    controls.delayMs = 200;
    text.setControls(controls);
    CHECK_FALSE(text.render(1000000000).visible);
    CHECK_FALSE(text.render(1199000000).visible);
    const player::SubtitleFrame shifted = text.render(1200000000);
    REQUIRE(shifted.visible);
    CHECK(shifted.cueStartMs == 1200);
    CHECK(shifted.cueEndMs == 2200);

    player::SubtitleCompositor bitmap;
    REQUIRE(bitmap.open(Fixture::openConfig(), error, detail));
    REQUIRE(bitmap.addBitmapCue(solidRect(10, 10, 20, 10, 0, 255, 0, 1000, 1000), error,
                                detail));
    REQUIRE(bitmap.render(1000000000).visible);
    bitmap.setControls(controls);
    CHECK_FALSE(bitmap.render(1000000000).visible);
    const player::SubtitleFrame late = bitmap.render(1200000000);
    REQUIRE(late.visible);
    CHECK(late.cueStartMs == 1200);
    CHECK(late.cueEndMs == 2200);
    CHECK(late.x == 10);
    CHECK(late.y == 10);
}

TEST_CASE("subtitle compositor: plain dialogue honours size, offset and background") {
    player::SubtitleCompositor compositor;
    player::SubtitleError error = player::SubtitleError::None;
    std::string detail;
    REQUIRE(compositor.open(Fixture::openConfig(), error, detail));
    compositor.addFont("DejaVuSans.ttf", readFixture("DejaVuSans.ttf"));
    player::SubtitleTextChunk cue{"0,0,Default,,0,0,0,,PLAIN DIALOGUE", 0, 3000};
    REQUIRE(compositor.addTextChunk(cue, error, detail));
    const player::SubtitleFrame base = compositor.render(1000000000);
    REQUIRE(base.visible);

    player::SubtitleControls larger;
    larger.sizeIndex = 4; // 77 px at 1080 reference
    larger.offset = player::SubtitleOffset::Top;
    larger.background = player::SubtitleBackground::Box;
    compositor.setControls(larger);
    const player::SubtitleFrame changed = compositor.render(1000000000);
    REQUIRE(changed.visible);
    CHECK(changed.height > base.height);
    CHECK(changed.y < base.y);
    CHECK(opaquePixels(changed) > opaquePixels(base));

    player::SubtitleControls none = larger;
    none.background = player::SubtitleBackground::None;
    compositor.setControls(none);
    const player::SubtitleFrame bare = compositor.render(1000000000);
    REQUIRE(bare.visible);
    CHECK(bare.rgba != changed.rgba);
    CHECK(opaquePixels(changed) > opaquePixels(bare));

    // Lower third sits above Bottom but below Top.
    player::SubtitleControls lower;
    lower.offset = player::SubtitleOffset::LowerThird;
    compositor.setControls(lower);
    const player::SubtitleFrame middle = compositor.render(1000000000);
    REQUIRE(middle.visible);
    CHECK(middle.y < base.y);
    CHECK(middle.y > changed.y);
}

TEST_CASE("subtitle compositor: authored ASS sign keeps placement and size; delay still shifts") {
    const std::string header = assHeader("DejaVu Sans");
    Fixture fixture(header);
    // Dialogue and a positioned sign share one authored style record.
    player::SubtitleTextChunk dialogue{"0,0,Default,,0,0,0,,DIALOGUE", 1000, 2000};
    player::SubtitleTextChunk sign{"1,0,Default,,0,0,0,,{\\pos(80,60)}SIGN", 1000, 2000};
    REQUIRE(fixture.compositor.addTextChunk(dialogue, fixture.error, fixture.detail));
    REQUIRE(fixture.compositor.addTextChunk(sign, fixture.error, fixture.detail));
    CHECK(fixture.compositor.authoredStyle());

    const player::SubtitleFrame before = fixture.compositor.render(1500000000);
    REQUIRE(before.visible);
    player::SubtitleControls overrides;
    overrides.sizeIndex = 4;
    overrides.offset = player::SubtitleOffset::Top;
    overrides.background = player::SubtitleBackground::Box;
    fixture.compositor.setControls(overrides);
    const player::SubtitleFrame after = fixture.compositor.render(1500000000);
    REQUIRE(after.visible);
    // Authored style/pixels are untouched by the disabled style overrides.
    CHECK(after.x == before.x);
    CHECK(after.y == before.y);
    CHECK(after.width == before.width);
    CHECK(after.height == before.height);
    CHECK(after.rgba == before.rgba);

    // Delay is a timing shift and is honoured for authored ASS too.
    overrides.delayMs = 200;
    fixture.compositor.setControls(overrides);
    CHECK_FALSE(fixture.compositor.render(1050000000).visible);
    const player::SubtitleFrame delayed = fixture.compositor.render(1300000000);
    REQUIRE(delayed.visible);
    CHECK(delayed.cueStartMs == 1200);
    CHECK(delayed.cueEndMs == 3200);
    CHECK(delayed.x == before.x);
    CHECK(delayed.y == before.y);
    CHECK(delayed.width == before.width);
    CHECK(delayed.height == before.height);
}

TEST_CASE("subtitle compositor: libass honours italic, bold, color, top alignment, and pos placement") {
    Fixture fixture(assHeader("DejaVu Sans"));

    auto addLine = [&](int ro, const std::string& text, int64_t startMs) {
        player::SubtitleTextChunk c;
        c.ass = std::to_string(ro) + ",0,Default,,0,0,0,," + text;
        c.startMs = startMs;
        c.durationMs = 2000;
        player::SubtitleError err = player::SubtitleError::None;
        std::string detail;
        REQUIRE(fixture.compositor.addTextChunk(c, err, detail));
    };

    // 1. Plain vs Italic vs Bold produce distinct glyph pixels
    addLine(0, "Hello World", 1000);
    addLine(1, "{\\i1}Hello World{\\i0}", 4000);
    addLine(2, "{\\b1}Hello World{\\b0}", 7000);
    // 2. Color override (ASS BBGGRR: &H00FFFF& = yellow -> R>200, G>200, B<50)
    addLine(3, "{\\c&H00FFFF&}Yellow Text{\\c}", 10000);
    // 3. Top-center placement {\an8} vs default bottom-center
    addLine(4, "{\\an8}Top Caption", 13000);
    // 4. Explicit {\pos(80,180)} placement inside the 640x360 Fixture canvas
    addLine(5, "{\\pos(80,180)}Pinned", 16000);

    const player::SubtitleFrame plain = fixture.compositor.render(1500LL * 1000000);
    const player::SubtitleFrame italic = fixture.compositor.render(4500LL * 1000000);
    const player::SubtitleFrame bold = fixture.compositor.render(7500LL * 1000000);
    const player::SubtitleFrame yellow = fixture.compositor.render(10500LL * 1000000);
    const player::SubtitleFrame top = fixture.compositor.render(13500LL * 1000000);
    const player::SubtitleFrame pinned = fixture.compositor.render(16500LL * 1000000);

    REQUIRE(plain.visible);
    REQUIRE(italic.visible);
    REQUIRE(bold.visible);
    REQUIRE(yellow.visible);
    REQUIRE(top.visible);
    REQUIRE(pinned.visible);

    CHECK(italic.rgba != plain.rgba);
    CHECK(bold.rgba != plain.rgba);
    // Top-aligned {\an8} renders near top of 640x360 frame; plain renders near bottom.
    CHECK(top.y < 100);
    CHECK(plain.y > 260);
    // Explicit {\pos(80,180)} lands near left-middle (far from centered bottom).
    CHECK(pinned.x < 120);
    CHECK(pinned.y >= 100);
    CHECK(pinned.y <= 220);

    // Confirm yellow pixels exist in the yellow cue (R>200, G>200, B<50, A>200).
    int yellowPixels = 0;
    for (size_t i = 0; i + 3 < yellow.rgba.size(); i += 4) {
        if (yellow.rgba[i] > 200 && yellow.rgba[i + 1] > 200 && yellow.rgba[i + 2] < 50 &&
            yellow.rgba[i + 3] > 200) {
            ++yellowPixels;
        }
    }
    CHECK(yellowPixels > 20);
}

#endif // SILO_HAVE_LIBASS

TEST_CASE("subtitle compositor: PGS endBitmapCuesAt trims lookahead cues and scales per-cue canvas") {
    player::SubtitleCompositor comp;
    player::SubtitleCompositor::Config cfg;
    cfg.canvasWidth = 1280;
    cfg.canvasHeight = 720;
    cfg.sourceWidth = 1280;
    cfg.sourceHeight = 720;
    player::SubtitleError err = player::SubtitleError::None;
    std::string detail;
    REQUIRE(comp.open(cfg, err, detail));

    player::SubtitleBitmapRect cue1;
    cue1.x = 480;
    cue1.y = 900;
    cue1.w = 96;
    cue1.h = 30;
    cue1.sourceWidth = 1920;
    cue1.sourceHeight = 1080;
    cue1.startMs = 10000;
    cue1.durationMs = 30000;
    cue1.rgba.assign(static_cast<size_t>(cue1.w * cue1.h * 4), 255);
    REQUIRE(comp.addBitmapCue(cue1, err, detail));

    comp.endBitmapCuesAt(13000);

    CHECK_FALSE(comp.render(9500LL * 1000000).visible);
    const player::SubtitleFrame shown = comp.render(11000LL * 1000000);
    REQUIRE(shown.visible);
    CHECK(shown.x == 320);
    CHECK(shown.y == 600);
    CHECK(shown.width == 64);
    CHECK(shown.height == 20);
    CHECK(shown.cueStartMs == 10000);
    CHECK(shown.cueEndMs == 13000);
    CHECK_FALSE(comp.render(13000LL * 1000000).visible);
}
