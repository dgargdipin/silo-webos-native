#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "player/media_io.hpp"          // SubtitleKey
#include "player/subtitle_controls.hpp"
#include "player/subtitle_decoder.hpp"  // SubtitleTextChunk, SubtitleBitmapRect

namespace player {

// Why a subtitle input or a render was refused. Reported, never guessed: an
// unrecognised failure is DecoderFailed/RenderFailed, not "malformed".
enum class SubtitleError {
    None,
    NoStream,        // the requested index is not a subtitle stream
    NoDecoder,       // no FFmpeg decoder, or no libass for a text cue
    NoFont,          // a text cue with no face to rasterise it (visible, not silent)
    Oversized,       // beyond the bounded input limits, refused instead of truncated
    Malformed,       // a header/cue the compositor cannot represent
    DecoderFailed,   // the decoder refused a selected packet
    RenderFailed,    // the compositor could not produce the frame
};
const char* subtitleErrorName(SubtitleError error);

// The composed overlay for one presentation time. `rgba` is the union of the
// visible cue layers (straight alpha, width*height*4) placed at (x, y) inside
// the layout canvas, so the overlay submission is one quad per frame.
struct SubtitleFrame {
    SubtitleKey key;             // subtitle identity the frame was composed for
    uint64_t renderSerial = 0;   // advances once per composed picture, never for a clear
    bool visible = false;        // false = clear the overlay
    int x = 0, y = 0;            // bounding box placement in canvas pixels
    int width = 0, height = 0;
    std::vector<uint8_t> rgba;
    // Span of the cues that produced the frame (0/0 when nothing is visible).
    int64_t cueStartMs = 0, cueEndMs = 0;
};

// Composes styled text cues (libass: fonts, sizes, colours, outlines,
// positioning and karaoke timing come from the script, never from a text shim)
// and bitmap cues (already-decoded paletted rects) into one overlay frame.
//
// It owns no thread and no I/O: SubtitleService feeds it decoded cues and asks
// for a frame at a presentation time. Without SILO_HAVE_LIBASS it still places
// bitmap cues; a text cue then fails as NoDecoder, which is a visible error
// state, not a silent plain-text fallback.
class SubtitleCompositor {
public:
    struct Config {
        // The LAYOUT canvas: the display surface the cues are positioned on.
        // libass needs it for alignment, font scale and margins, so it is the
        // screen and not the video: a cue laid out for a 320x180 video would
        // land tiny in the corner of a 1080p panel. The composed frame stays
        // the cue's own bounding box inside this canvas, so the buffer never
        // grows to the frame.
        int canvasWidth = 1920;
        int canvasHeight = 1080;
        // Canvas the bitmap cues are authored on (the video's own size, scaled
        // to the layout canvas).
        int sourceWidth = 1920;
        int sourceHeight = 1080;
        // Family the built-in style asks for (external subtitles carry no
        // style of their own). Matches the face shipped with the app.
        std::string defaultFontFamily = "DejaVu Sans";
        // Bound on retained bitmap cues: a display set is placed by its own
        // start/duration, so history only has to cover what can still show.
        size_t maxBitmapCues = 256;
    };

    SubtitleCompositor();
    ~SubtitleCompositor();
    SubtitleCompositor(const SubtitleCompositor&) = delete;
    SubtitleCompositor& operator=(const SubtitleCompositor&) = delete;
    // A track is proven on a candidate compositor and installed by taking it:
    // nothing the committed selection already holds is torn down by an install
    // that has not succeeded yet.
    SubtitleCompositor(SubtitleCompositor&& other) noexcept;
    SubtitleCompositor& operator=(SubtitleCompositor&& other) noexcept;

    bool open(const Config& cfg, SubtitleError& error, std::string& detail);
    void close();
    bool isOpen() const;

    // Font attachment (container-provided face). Call before the first render.
    void addFont(const std::string& name, const std::string& data);

    // ASS/SSA codec-private header: styles, fonts, play resolution. Without it
    // a plain-text cue falls back to the built-in style below, which is what an
    // external SRT track uses.
    bool processCodecPrivate(const std::vector<uint8_t>& data, SubtitleError& error,
                            std::string& detail);
    bool useDefaultStyle(SubtitleError& error, std::string& detail);
    // Owner ruling 7 controls. Delay shifts the query clock for every track;
    // style overrides apply only to the generated built-in style of plain
    // dialogue, never to an authored ASS script (positioned signs, drawings,
    // animations and shared style records are kept verbatim).
    void setControls(const SubtitleControls& controls);
    const SubtitleControls& controls() const { return controls_; }
    bool authoredStyle() const { return authoredStyle_; }
    // `chunk.ass` carries its own ReadOrder, and libass treats a repeated
    // ReadOrder as the same event: a track's chunks must number their events.
    bool addTextChunk(const SubtitleTextChunk& chunk, SubtitleError& error, std::string& detail);
    bool addBitmapCue(const SubtitleBitmapRect& cue, SubtitleError& error, std::string& detail);
    // Ends any earlier bitmap cue whose active span extends past endMs (used
    // for PGS clear/replacement display sets while preserving lookahead cues).
    void endBitmapCuesAt(int64_t endMs);

    // Seek / new selection: every buffered cue belongs to the old identity.
    void flush();

    // Compose the overlay at a presentation time. Never fails: a render failure
    // is published as an empty (invisible) frame and the error is kept for the
    // next frame, so the overlay is cleared instead of showing a stale cue.
    SubtitleFrame render(int64_t presentationNs);

    // True once libass reported that it could not resolve a face for a cue. It
    // reports that through its logger, not through a return code, and a cue with
    // no face draws nothing: the caller publishes it instead of leaving an
    // overlay that silently never appears. Sticky for the open() lifetime.
    bool fontFailed() const;

    // Cues whose span contains `presentationNs`. A cue can be in progress and
    // still compose no pixels (no face, empty text), so this is the count the
    // caller publishes beside a render that produced none.
    size_t activeCues(int64_t presentationNs) const;

    size_t textCues() const { return textSpans_.size(); }
    size_t bitmapCues() const { return bitmapCues_.size(); }
    uint64_t renders() const { return renderSerial_; }

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    Config cfg_;
    std::vector<SubtitleBitmapRect> bitmapCues_;
    // Presentation span of every text cue fed to libass: libass answers with
    // the glyphs visible at a time, not with the cues that produced them.
    std::vector<std::pair<int64_t, int64_t>> textSpans_;
    // Bitmaps copied out of the libass frame, reused between renders.
    std::vector<std::shared_ptr<std::vector<uint8_t>>> owned_;
    uint64_t renderSerial_ = 0;
    bool open_ = false;
    SubtitleControls controls_;
    // True after a script header was accepted: libass owns authored styling,
    // so only Delay (a timing shift) may touch it.
    bool authoredStyle_ = false;
    bool builtInStyle_ = false;
    // Retained chunks let a built-in style change be reapplied in one pass
    // without touching authored scripts.
    std::vector<SubtitleTextChunk> textChunks_;
};

} // namespace player
