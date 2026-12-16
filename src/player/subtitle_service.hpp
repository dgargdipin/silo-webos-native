#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include "player/media_io.hpp"
#include "player/subtitle_compositor.hpp"
#include "player/subtitle_controls.hpp"

namespace player {

struct StreamInfo;

// The face the IPK ships next to the binary, resolved with the same app-dir rule
// main.cpp loads the UI's own text engine with. The device has no fontconfig, so
// this file is the only face libass can be given.
std::string defaultSubtitleFontPath();

// What the frame thread publishes to the subtitle worker: the verified player
// clock and whether it is advancing. A paused sample freezes the overlay where
// it is (karaoke included), because the worker only recomposes when
// presentation moves.
struct SubtitleClockSample {
    bool hasPresentation = false;
    int64_t presentationNs = 0;
    bool playing = false;
};

// What a subtitle selection request actually became. `applied` is the state the
// producer/service published, never the request echoed back, so a refused
// initialization is visible instead of looking selected.
struct SelectionResult {
    int requested = -1;
    int applied = -1;
    uint64_t revision = 0;
    bool appliedKnown = false;
    std::string error; // empty = no error
};

// Decodes and composes subtitles off the frame thread and publishes one ready
// overlay frame keyed by the subtitle identity it belongs to.
//
// - ONE worker thread owns the FFmpeg subtitle decoder (bitmap codecs), the
//   face, the libass library/renderer/track (styled text: fonts, sizes,
//   colours, outlines, positioning and karaoke timing all come from the script,
//   never from a plain-text shim) and their destruction. It feeds cue history
//   from the MediaIo subtitle lane and composes frames; the frame thread never
//   opens a decoder or reads a font.
// - Every render is bound to the identity captured BEFORE it: a cue from an
//   older segment or selection revision can neither be composed nor published
//   under the identity that replaced it, so a seek can never show the previous
//   cue on the new picture.
// - The frame thread only publishes the clock and takes the newest frame, so no
//   decode, font layout or pixel work happens there.
// - A plain-text fallback is never silent: without libass a text cue fails as
//   SubtitleError::NoDecoder, and a text track drawn with the built-in style
//   because it carries no script of its own says so in State::degradation.
class SubtitleService {
public:
    struct Config {
        // The LAYOUT canvas the cues are positioned against: the display surface
        // (libass needs it for positioning, font scale and margins), not the
        // video. 0 = the caller observed no display size: the canvas falls back
        // to the routed video and State::degradation says so.
        int displayWidth = 1920;
        int displayHeight = 1080;
        // The video the attempt routes, which an unknown display falls back to.
        // 0 = unknown, which leaves the compositor's own canvas.
        int videoWidth = 0;
        int videoHeight = 0;
        // Bounds on every input the worker accepts: oversized or malformed
        // input is classified, never silently truncated.
        size_t maxCodecPrivateBytes = 256u * 1024u;
        size_t maxChunkBytes = 64u * 1024u;
        size_t maxCues = 4096;
        size_t maxFonts = 16;
        size_t maxFontBytes = 4u * 1024u * 1024u;
        // Face used when the container carries no font attachment: the packaged
        // face is registered with libass explicitly, because the device resolves
        // no family for it. The application passes the same face its UI loads;
        // empty means `defaultSubtitleFontPath()`, so a caller with nothing to
        // say about fonts still gets one. A path that is not a readable face
        // refuses a text selection with SubtitleError::NoFont instead of leaving
        // an overlay that draws nothing.
        std::string defaultFontPath = defaultSubtitleFontPath();
        // Recompose cadence while the clock advances. Karaoke needs finer than
        // the frame thread's own sampling, and 40 ms is bounded work per second
        // on the two cores this device has.
        int64_t recomposeIntervalNs = 40LL * 1000 * 1000;
        // Worker wake with no packet and no clock activity.
        int64_t idleWaitNs = 20LL * 1000 * 1000;
    };

    // The published subtitle state. Every unknown fact stays unknown:
    // backend is "none" and the error is None until something is selected.
    struct State {
        int selected = -1;
        std::string backend = "none"; // "ass" | "bitmap" | "none"
        // The stream an install is in flight for (-1 = none). `selected` is the
        // committed track only, so a selection is never published as applied
        // before its decoder, face and renderer are ready.
        int installing = -1;
        uint64_t revision = 0;
        SubtitleKey key;
        SubtitleClockSample clock;
        int64_t cueStartNs = 0;
        int64_t cueEndNs = 0;
        // P0-9 controls: the viewer's current values and whether the active
        // renderer can honour the style rows (Size/Offset/Background). Bitmap
        // cues and authored ASS keep authored pixels, so those rows publish a
        // visible reason and stay disabled; Delay and Reset remain available.
        SubtitleControls controls;
        bool styleControlsSupported = false;
        std::string styleControlsReason = "No subtitle track selected";
        // Pixels are on the display path: the frame was composed AND the display
        // owner accepted it for drawing (presentedSerial).
        bool visible = false;
        // Placement of the visible overlay inside the display surface.
        int x = 0, y = 0, width = 0, height = 0;
        uint64_t renderSerial = 0;
        // The render serial the display path accepted. Behind renderSerial means
        // a composed overlay no display has taken yet: not visible, and the
        // reason is those two numbers, not a claim.
        uint64_t presentedSerial = 0;
        uint64_t staleRejected = 0;
        size_t cues = 0;  // cue history the compositor holds
        size_t fonts = 0; // faces registered with the renderer
        // Empty when the picture is what the track authored. Otherwise why not,
        // comma-separated when more than one substitution applies (e.g.
        // "built_in_style,display_canvas_unknown"): a substitution is published,
        // never silent.
        std::string degradation;
        SubtitleError error = SubtitleError::None;
        std::string errorDetail;
        // The chain between "the demuxer read a subtitle packet" and "a cue is
        // on screen", counted separately so a link that produces nothing is
        // visible instead of looking like a cue still to come. Zeros are honest:
        // an attempt that never read a cue published none.
        struct Diagnostics {
            uint64_t packetsRead = 0;         // subtitle packets the demuxer produced
            uint64_t packetsPushed = 0;       // handed to the service mailbox
            uint64_t packetsDroppedStale = 0; // key mismatch: not this identity's
            uint64_t packetsDecoded = 0;      // accepted by the decoder
            size_t cuesActive = 0;            // cues in progress at the composed clock
            uint64_t composeAttempts = 0;     // renders asked of the compositor
            uint64_t composeEmpty = 0;        // renders that produced no pixels
            bool fontLoaded = false;          // a face is registered with libass
            // Span of the last picture that was actually composed.
            bool hasCueSpan = false;
            int64_t lastCueStartNs = 0;
            int64_t lastCueEndNs = 0;
        } diagnostics;
    };

    explicit SubtitleService(MediaIo& io);
    SubtitleService(MediaIo& io, Config cfg);
    ~SubtitleService();
    SubtitleService(const SubtitleService&) = delete;
    SubtitleService& operator=(const SubtitleService&) = delete;

    // Frame-thread commands. `key` names the A/V attempt as it is: a
    // subtitle-only selection never invalidates video/audio in flight. Only the
    // codec's existence is checked here; the decoder, the face and the renderer
    // are opened by the worker on a candidate of its own. The selection is
    // committed (and `selected` moves) only once that candidate is ready; a
    // selection that cannot be installed leaves the previous one applied, says
    // why, and asks the producer for the previous track again.
    bool select(AttemptKey key, const StreamInfo& stream, SelectionResult& result);
    bool disable(AttemptKey key, SelectionResult& result);
    // Container font attachment. Refused (classified) beyond the bounds.
    bool addFont(const std::string& name, const std::string& data, SubtitleError& error);

    // Frame-thread clock publication; the worker composes off this sample.
    void setClock(const SubtitleClockSample& sample);
    // Applies the P0-9 controls to the active (and future) selection. Delay is
    // honoured by every renderer; style overrides apply only to the generated
    // plain-dialogue style and are ignored for authored ASS. Returns true when
    // the request was admitted (the published State carries the clamped values).
    bool setControls(const SubtitleControls& controls);

    // Take the pixels off the display now: a seek or an "off" hands an explicit
    // cleared frame to the caller of this call, and a render already in flight is
    // dropped instead of republishing the cue afterwards.
    void withdraw();

    // The display path accepted the frame with this render serial for drawing.
    // `visible` is only published for a picture it took: a composed overlay no
    // display received stays invisible with its serial named.
    void present(uint64_t renderSerial);

    // The newest composed frame, revalidated against the identity that is
    // current now: a frame composed for a superseded identity is handed out as
    // an explicit cleared one, so an old render never carries a new identity.
    // Bounded to one entry: an overlay is a state, not a queue.
    bool takeFrame(SubtitleFrame& out);
    SubtitleFrame frame() const;
    State state() const;

    // Stops admission, wakes and joins the worker. On return no subtitle thread
    // is running, so the media producer it reads from may be closed; the last
    // state stays readable. Idempotent; true means the worker is not running.
    bool stop();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// The `subtitles` object of /state: a fact not observed is null, never invented.
std::string subtitleStateJson(const SubtitleService::State& state);

} // namespace player
