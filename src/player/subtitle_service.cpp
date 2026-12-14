#include "player/subtitle_service.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <mutex>
#include <optional>
#include <stop_token>
#include <thread>
#include <utility>
#include <vector>

#include <filesystem>
#include <fstream>

#include "player/demuxer.hpp" // StreamInfo
#include "player/subtitle_decoder.hpp"
#include <nlohmann/json.hpp>

namespace player {

std::string defaultSubtitleFontPath() {
    const char* dirEnv = std::getenv("SILO_DEBUG_DIR");
    const std::string dir =
        (dirEnv && *dirEnv)
            ? dirEnv
            : "/media/developer/apps/usr/palm/applications/dev.ether.silowebos.native";
    return dir + "/DejaVuSans.ttf";
}

namespace {

// The container's own faces: a script carrying a [Fonts] section needs no face
// from the bundle.
bool hasEmbeddedFonts(const std::vector<uint8_t>& extradata, size_t maxBytes) {
    if (extradata.empty() || extradata.size() >= maxBytes) return false;
    return std::string(reinterpret_cast<const char*>(extradata.data()), extradata.size())
               .find("[Fonts]") != std::string::npos;
}

} // namespace

struct SubtitleService::Impl {
    // Nothing is opened or read here: the worker owns the decoder, the face and
    // the renderer, so constructing the service cannot block the frame thread on
    // a font file or a codec.
    Impl(MediaIo& media, Config config)
        : io(media), cfg(std::move(config)),
          facePath(cfg.defaultFontPath.empty() ? defaultSubtitleFontPath()
                                               : cfg.defaultFontPath) {
        thread = std::jthread([this](std::stop_token stop) { run(std::move(stop)); });
    }

    ~Impl() { shutdown(); }

    // Stops admission, wakes and joins the worker. The join happens here, not in
    // the destructor, so a caller can close the media producer afterwards
    // knowing no subtitle thread is left. Nothing is joined while holding the
    // lock, and the worker never joins itself.
    bool shutdown() {
        {
            std::lock_guard<std::mutex> lock(mutex);
            stopping = true;
        }
        cv.notify_all();
        if (!thread.joinable()) return true; // already joined
        thread.request_stop();
        cv.notify_all();
        if (thread.get_id() == std::this_thread::get_id()) return false;
        thread.join();
        return true;
    }

    // The bundled face is registered as an attachment: the renderer runs with
    // no system font provider (the device cannot write a fontconfig cache), so
    // this is the only face it can resolve. Read once, by the worker, when the
    // first selection is installed; a face that cannot be read is a published
    // reason, never an overlay that draws nothing.
    void ensureDefaultFont() {
        std::call_once(fontOnce, [this] {
            std::error_code ec;
            const auto size = std::filesystem::file_size(facePath, ec);
            if (ec || size == 0 || size > cfg.maxFontBytes) {
                fontFailure = "default subtitle font " + facePath + " is unusable";
                return;
            }
            std::ifstream file(facePath, std::ios::binary);
            if (!file) {
                fontFailure = "default subtitle font " + facePath + " cannot be opened";
                return;
            }
            std::string data((std::istreambuf_iterator<char>(file)),
                             std::istreambuf_iterator<char>());
            const std::string name = std::filesystem::path(facePath).filename().string();
            std::lock_guard<std::mutex> lock(mutex);
            fonts.emplace_back(name, std::move(data));
        });
    }

    // ---- frame thread ----

    bool admitSelection(AttemptKey attemptKey, const StreamInfo& stream, SelectionResult& result) {
        State before = currentState();
        result = SelectionResult{};
        result.requested = stream.index;
        if (stream.kind != StreamKind::Subtitle) {
            result.applied = before.selected;
            result.appliedKnown = before.selected >= 0;
            result.revision = before.revision;
            result.error = "stream " + std::to_string(stream.index) + " is not a subtitle stream";
            publishError(SubtitleError::NoStream, result.error);
            return false;
        }
        // The decoder itself is created and opened by the worker (see
        // syncSelection): a track this build cannot decode is still refused
        // synchronously, but no codec context, font or renderer is touched on
        // the caller's thread and no media I/O happens here.
        std::string detail;
        if (!SubtitleDecoder::supported(stream, detail)) {
            result.applied = before.selected;
            result.appliedKnown = before.selected >= 0;
            result.revision = before.revision;
            result.error = "subtitle decoder unavailable: " + detail;
            // The previous selection stays applied: nothing was committed.
            publishError(SubtitleError::NoDecoder, result.error);
            return false;
        }
        // A text track is only worth admitting with a face to draw it: libass
        // with no resolvable font composites nothing at all, so an admitted
        // selection would look like a cue that never came. The stat is the only
        // I/O the frame thread does here; the bytes are still read by the worker.
        if (!hasFaceFor(stream)) {
            result.applied = before.selected;
            result.appliedKnown = before.selected >= 0;
            result.revision = before.revision;
            result.error = "no subtitle font: " + facePath + " is not a readable face";
            publishError(SubtitleError::NoFont, result.error);
            return false;
        }
        if (!io.selectSubtitle(attemptKey, stream.index)) {
            result.applied = before.selected;
            result.appliedKnown = before.selected >= 0;
            result.revision = before.revision;
            result.error = "media producer refused the subtitle selection";
            publishError(SubtitleError::NoDecoder, result.error);
            return false;
        }
        {
            const SubtitleIoState ios = io.subtitleState();
            std::lock_guard<std::mutex> lock(mutex);
            pending.has = true;
            pending.stream = stream;
            pending.decoder = std::make_unique<SubtitleDecoder>();
            pending.off = false;
            selected = stream.index;
            backend = "none"; // nothing is open until the worker opened it
            degradation.clear();
            // The producer advanced the identity at admission, so the revision
            // a result reports is the observed one, not one this layer guessed.
            key = ios.key;
        }
        cv.notify_all();
        State after = currentState();
        result.applied = after.selected;
        result.appliedKnown = after.selected >= 0;
        result.revision = after.revision;
        result.error.clear();
        return true;
    }

    bool admitDisable(AttemptKey attemptKey, SelectionResult& result) {
        result = SelectionResult{};
        result.requested = -1;
        if (!io.selectSubtitle(attemptKey, -1)) {
            State before = currentState();
            result.applied = before.selected;
            result.appliedKnown = before.selected >= 0;
            result.revision = before.revision;
            result.error = "media producer refused the subtitle selection";
            publishError(SubtitleError::NoDecoder, result.error);
            return false;
        }
        {
            const SubtitleIoState ios = io.subtitleState();
            std::lock_guard<std::mutex> lock(mutex);
            pending.has = true;
            pending.stream = StreamInfo{};
            pending.decoder.reset();
            pending.off = true;
            selected = -1;
            backend = "none";
            degradation.clear();
            // Off is a state, not a failure: the previous track's error is not
            // this one's.
            error = SubtitleError::None;
            errorDetail.clear();
            key = ios.key;
            // "Off" is admitted here, so the picture goes away here: the clear
            // does not wait for the worker's next wake.
            ready = SubtitleFrame{};
            ready.key = key;
            ready.renderSerial = renderSerial;
            ++readySerial;
            hasReady = true;
        }
        cv.notify_all();
        result.applied = -1;
        result.appliedKnown = false;
        result.revision = currentState().revision;
        return true;
    }

    // Whether the track can be drawn at all: a bitmap codec carries its own
    // pixels, a text codec needs a face from the container or from the bundle.
    bool hasFaceFor(const StreamInfo& stream) {
        if (SubtitleDecoder::isBitmapCodecName(stream.codecName)) return true;
        if (hasEmbeddedFonts(stream.extradata, cfg.maxCodecPrivateBytes)) return true;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (!fonts.empty()) return true;
        }
        std::error_code ec;
        const auto size = std::filesystem::file_size(facePath, ec);
        return !ec && size > 0 && size <= cfg.maxFontBytes;
    }

    bool admitFont(const std::string& name, const std::string& data, SubtitleError& error) {
        std::lock_guard<std::mutex> lock(mutex);
        if (data.empty()) {
            error = SubtitleError::Malformed;
            publishErrorLocked(SubtitleError::Malformed, "empty font attachment");
            return false;
        }
        if (data.size() > cfg.maxFontBytes || fonts.size() >= cfg.maxFonts) {
            error = SubtitleError::Oversized;
            publishErrorLocked(SubtitleError::Oversized,
                               "font attachment " + name + " is " + std::to_string(data.size()) +
                                   " bytes");
            return false;
        }
        fonts.emplace_back(name, data);
        error = SubtitleError::None;
        return true;
    }

    void setClock(const SubtitleClockSample& sample) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (sample.hasPresentation == clock.hasPresentation &&
                sample.presentationNs == clock.presentationNs && sample.playing == clock.playing)
                return;
            clock = sample;
        }
        cv.notify_all();
    }

    bool takeFrame(SubtitleFrame& out) {
        std::lock_guard<std::mutex> lock(mutex);
        if (!hasReady || readySerial == takenSerial) return false;
        out = ready;
        takenSerial = readySerial;
        if (!(out.key == key)) {
            // The identity moved after this picture was composed: it is handed
            // out as the cleared overlay of the identity that is current now,
            // never as a new cue of it.
            ++staleRejected;
            out = SubtitleFrame{};
            out.key = key;
            out.renderSerial = renderSerial;
        }
        return true;
    }

    SubtitleFrame currentFrame() {
        std::lock_guard<std::mutex> lock(mutex);
        return ready;
    }

    State currentState() {
        std::lock_guard<std::mutex> lock(mutex);
        State out;
        out.selected = selected;
        out.backend = backend;
        out.revision = key.revision;
        out.key = key;
        out.clock = clock;
        out.visible = ready.visible;
        out.renderSerial = ready.renderSerial;
        out.x = ready.x;
        out.y = ready.y;
        out.width = ready.width;
        out.height = ready.height;
        out.cueStartNs = ready.visible ? ready.cueStartMs * 1000000 : 0;
        out.cueEndNs = ready.visible ? ready.cueEndMs * 1000000 : 0;
        out.staleRejected = staleRejected;
        out.cues = cueCount;
        out.fonts = fonts.size();
        out.degradation = degradation;
        out.error = error;
        out.errorDetail = errorDetail;
        out.diagnostics.packetsRead = ioState.produced;
        out.diagnostics.packetsPushed = ioState.lastSequence;
        out.diagnostics.packetsDroppedStale = packetsStaleDropped + ioState.stale;
        out.diagnostics.packetsDecoded = packetsDecoded;
        out.diagnostics.cuesActive = cuesActive;
        out.diagnostics.composeAttempts = composeAttempts;
        out.diagnostics.composeEmpty = composeEmpty;
        out.diagnostics.fontLoaded = !fonts.empty();
        out.diagnostics.hasCueSpan = hasCueSpan;
        out.diagnostics.lastCueStartNs = lastCueStartNs;
        out.diagnostics.lastCueEndNs = lastCueEndNs;
        return out;
    }

    void publishError(SubtitleError kind, const std::string& detail) {
        std::lock_guard<std::mutex> lock(mutex);
        publishErrorLocked(kind, detail);
    }

    // ---- worker thread ----

    void run(std::stop_token stop) {
        for (;;) {
            {
                std::unique_lock<std::mutex> lock(mutex);
                cv.wait_for(lock, std::chrono::nanoseconds(cfg.idleWaitNs),
                            [&] { return stopping || pending.has; });
                if (stopping || stop.stop_requested()) break;
            }
            pump();
        }
        compositor.close();
        decoder.reset();
    }

    void pump() {
        // One snapshot of the producer's lane per wake: its counters are the first
        // half of the published chain (packets read, packets pushed).
        {
            const SubtitleIoState sampled = io.subtitleState();
            std::lock_guard<std::mutex> lock(mutex);
            ioState = sampled;
        }
        syncSelection();
        syncIdentity();
        drainCues();
        compose();
    }

    // A command admitted by the frame thread becomes the worker's track: the
    // decoder is opened, the face read, the compositor configured and the track
    // created here, so no codec, font layout or libass call happens on the frame
    // thread.
    void syncSelection() {
        Pending taken;
        SubtitleKey installed;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (!pending.has) return;
            taken.stream = pending.stream;
            taken.decoder = std::move(pending.decoder);
            taken.off = pending.off;
            pending.has = false;
            pending.stream = StreamInfo{};
            pending.off = false;
            installed = key;
        }
        compositor.flush();
        cueCount = 0;
        fontFailureReported = false;
        hasStream = !taken.off;
        stream = taken.stream;
        {
            // A fresh selection owns the outcome: the previous selection's error
            // is not this track's.
            std::lock_guard<std::mutex> lock(mutex);
            error = SubtitleError::None;
            errorDetail.clear();
            backend = "none";
            cuesActive = 0;
            degradation.clear();
        }
        decoder = std::move(taken.decoder);
        if (taken.off) {
            publishCleared();
            return;
        }
        ensureDefaultFont();
        if (decoder) {
            std::string detail;
            if (!decoder->open(stream, detail)) {
                decoder.reset();
                publishErrorFor(installed, SubtitleError::NoDecoder,
                                "subtitle decoder unavailable: " + detail);
                publishCleared();
                return;
            }
            const bool bitmap = decoder->isBitmapCodec();
            // Only this selection's own facts: a disable or a newer selection
            // admitted while the decoder was opening must not be overwritten by
            // the install it replaced.
            if (isCurrent(installed)) {
                std::lock_guard<std::mutex> lock(mutex);
                backend = bitmap ? "bitmap" : "ass";
            }
        }
        SubtitleError error = SubtitleError::None;
        std::string detail;
        SubtitleCompositor::Config cc;
        cc.width = cfg.canvasWidth;
        cc.height = cfg.canvasHeight;
        cc.sourceWidth = stream.width > 0 ? stream.width : cfg.canvasWidth;
        cc.sourceHeight = stream.height > 0 ? stream.height : cfg.canvasHeight;
        if (!compositor.open(cc, error, detail)) {
            publishErrorFor(installed, error, detail);
            publishCleared();
            return;
        }
        std::vector<std::pair<std::string, std::string>> attachments;
        {
            std::lock_guard<std::mutex> lock(mutex);
            attachments = fonts;
        }
        for (const auto& font : attachments) compositor.addFont(font.first, font.second);
        // A text cue with no face at all draws nothing; that is reported as a
        // visible error instead of an overlay that silently never appears.
        if (!(decoder && decoder->isBitmapCodec())) {
            bool haveFace = hasEmbeddedFonts(stream.extradata, cfg.maxCodecPrivateBytes);
            {
                std::lock_guard<std::mutex> lock(mutex);
                haveFace = haveFace || !fonts.empty();
            }
            if (!haveFace)
                publishErrorFor(installed, SubtitleError::NoFont,
                                fontFailure.empty() ? std::string("no subtitle font available")
                                                    : fontFailure);
        }
        // Styled text comes from the stream's own header: fonts, sizes, colours,
        // outlines, positioning and karaoke timings are libass's, not ours.
        bool styled = false;
        if (!(decoder && decoder->isBitmapCodec()) && !stream.extradata.empty()) {
            if (stream.extradata.size() > cfg.maxCodecPrivateBytes) {
                publishErrorFor(installed, SubtitleError::Oversized,
                                "subtitle header is " + std::to_string(stream.extradata.size()) +
                                    " bytes");
            } else if (!compositor.processCodecPrivate(stream.extradata, error, detail)) {
                publishErrorFor(installed, error, detail);
            } else {
                styled = true;
            }
        }
        // A text track that carries no script of its own (an external SRT or
        // WebVTT) has no styling to honour: it is drawn with the built-in style,
        // and that substitution is published instead of looking authored.
        if (decoder && !decoder->isBitmapCodec() && !styled && isCurrent(installed)) {
            std::lock_guard<std::mutex> lock(mutex);
            if (degradation.empty()) degradation = "built_in_style";
        }
        publishCleared();
    }

    // A selection the worker installed publishes its facts only while it is
    // still the current identity: the frame thread may have admitted a newer
    // selection or a disable while the older one was being opened.
    bool isCurrent(const SubtitleKey& candidate) {
        std::lock_guard<std::mutex> lock(mutex);
        return candidate == key;
    }

    void publishErrorFor(const SubtitleKey& installed, SubtitleError kind,
                         const std::string& detail) {
        std::lock_guard<std::mutex> lock(mutex);
        if (!(installed == key)) return;
        publishErrorLocked(kind, detail);
    }

    // A new subtitle identity (seek segment, selection revision, or the
    // producer turning the lane off) invalidates every cue already composed or
    // buffered: nothing from the old identity may reach the new picture.
    void syncIdentity() {
        const SubtitleIoState ios = io.subtitleState();
        bool changed = false;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (!(ios.key == key)) {
                key = ios.key;
                changed = true;
            }
        }
        if (!changed) return;
        compositor.flush();
        cueCount = 0;
        cuesActive = 0;
        if (decoder) decoder->close();
        if (decoder && hasStream) {
            std::string detail;
            if (!decoder->open(stream, detail))
                publishError(SubtitleError::NoDecoder, "subtitle decoder restart failed: " + detail);
        }
        publishCleared();
    }

    void drainCues() {
        for (int i = 0; i < 32; ++i) {
            std::optional<IoSubtitlePacket> packet = io.pollSubtitlePacket();
            if (!packet) return;
            SubtitleKey current;
            {
                std::lock_guard<std::mutex> lock(mutex);
                current = key;
            }
            if (!(packet->key == current)) {
                // Belongs to the identity the worker already left.
                std::lock_guard<std::mutex> lock(mutex);
                ++staleRejected;
                ++packetsStaleDropped;
                continue;
            }
            if (!decoder) continue;
            DecodedSubtitle decoded;
            if (!decoder->decode(packet->packet, decoded)) {
                publishError(SubtitleError::DecoderFailed,
                             "subtitle decoder refused a packet of stream " +
                                 std::to_string(packet->packet.streamIndex));
                continue;
            }
            {
                std::lock_guard<std::mutex> lock(mutex);
                ++packetsDecoded;
            }
            for (const SubtitleTextChunk& chunk : decoded.text) {
                if (chunk.ass.size() > cfg.maxChunkBytes) {
                    publishError(SubtitleError::Oversized,
                                 "text cue of " + std::to_string(chunk.ass.size()) + " bytes");
                    continue;
                }
                SubtitleError error = SubtitleError::None;
                std::string detail;
                if (!compositor.addTextChunk(chunk, error, detail)) {
                    // A styled cue this build cannot render is a visible error,
                    // never silently plain: libass owns the presentation.
                    publishError(error, detail);
                    continue;
                }
                ++cueCount;
                cuesDirty = true;
            }
            for (const SubtitleBitmapRect& rect : decoded.bitmaps) {
                SubtitleError error = SubtitleError::None;
                std::string detail;
                if (!compositor.addBitmapCue(rect, error, detail)) {
                    publishError(error, detail);
                    continue;
                }
                ++cueCount;
                cuesDirty = true;
            }
            if (cueCount > cfg.maxCues) {
                // Bounded history: a stream that never signals a clear must not
                // grow the cue set without limit.
                compositor.flush();
                cueCount = 0;
            }
        }
    }

    // Compose when the clock moved: the sample is the only thing a frame may
    // be composed at, so a paused clock literally freezes the overlay.
    void compose() {
        SubtitleClockSample sample;
        SubtitleKey captured;
        {
            std::lock_guard<std::mutex> lock(mutex);
            sample = clock;
            // The identity the picture belongs to is taken BEFORE the render:
            // a render that started before a seek can never be published under
            // the identity that seek installed.
            captured = key;
            if (selected < 0 || !decoder) return;
        }
        if (!sample.hasPresentation) return;
        // Fresh cues are composed at once (a cue that just arrived is due at
        // the current time); otherwise only a clock that moved far enough is.
        const bool clockMoved = !composedClock.hasPresentation ||
                                sample.presentationNs != composedClock.presentationNs;
        const bool farEnough = !composedClock.hasPresentation ||
                               sample.presentationNs < composedClock.presentationNs ||
                               sample.presentationNs - composedClock.presentationNs >=
                                   cfg.recomposeIntervalNs;
        if (!cuesDirty && !(clockMoved && farEnough)) return;
        SubtitleFrame frame = compositor.render(sample.presentationNs);
        // Cues in progress at the same presentation: a render that produced no
        // pixels while a cue was due is the difference this counter names.
        const size_t active = compositor.activeCues(sample.presentationNs);
        cuesDirty = false;
        frame.key = captured;
        // libass says it has no face through its logger, not a return code: a cue
        // that produced no glyphs is published as the reason, never as an empty
        // overlay that looks like a cue still to come.
        if (!fontFailureReported && compositor.fontFailed()) {
            fontFailureReported = true;
            publishError(SubtitleError::NoFont,
                         "no face was resolved for a cue of the selected track");
        }
        std::lock_guard<std::mutex> lock(mutex);
        ++composeAttempts;
        cuesActive = active;
        if (frame.visible) {
            hasCueSpan = true;
            lastCueStartNs = frame.cueStartMs * 1000000;
            lastCueEndNs = frame.cueEndMs * 1000000;
        } else {
            ++composeEmpty;
        }
        if (!(captured == key)) {
            // The identity moved while this frame was being composed: it shows a
            // picture that is already gone, so it is dropped rather than
            // published (the identity change published its own cleared frame).
            ++staleRejected;
            return;
        }
        composedClock = sample;
        if (frame.visible) {
            // Only a picture composed for a cue in progress is a render: the
            // serial is the evidence that something was drawn, so it does not
            // move between cues.
            frame.renderSerial = ++renderSerial;
            ready = std::move(frame);
            ++readySerial;
            hasReady = true;
        } else if (ready.visible) {
            // The cue that was on screen is over: withdrawn under the identity
            // that is current now, claiming no render for the clear.
            ready = SubtitleFrame{};
            ready.key = key;
            ready.renderSerial = renderSerial;
            ++readySerial;
            hasReady = true;
        }
    }

    // An overlay that must be cleared: published as an explicit invisible frame
    // so the frame thread can never keep showing the cue of a dead identity.
    void publishCleared() {
        // The next compose must not be skipped for cadence: the overlay was just
        // cleared and whatever is due at this presentation time has to be
        // re-evaluated.
        composedClock.hasPresentation = false;
        std::lock_guard<std::mutex> lock(mutex);
        SubtitleFrame frame;
        frame.key = key;
        // A clear is not a render: the serial stays where the last picture left
        // it, monotonic across clears.
        frame.renderSerial = renderSerial;
        ready = std::move(frame);
        ++readySerial;
        hasReady = true;
    }

    void publishErrorLocked(SubtitleError kind, const std::string& detail) {
        error = kind;
        errorDetail = detail;
    }

    struct Pending {
        bool has = false;
        StreamInfo stream;
        std::unique_ptr<SubtitleDecoder> decoder;
        bool off = false;
    };

    MediaIo& io;
    const Config cfg;
    // The face registered with libass when the container provides none: the
    // packaged one unless the application passed the face its UI loads.
    const std::string facePath;

    mutable std::mutex mutex;
    std::condition_variable cv;
    bool stopping = false;

    // Worker-thread state: the decoder and the compositor are touched by the
    // worker only, after the frame thread handed them over.
    std::unique_ptr<SubtitleDecoder> decoder;
    SubtitleCompositor compositor;
    StreamInfo stream;
    bool hasStream = false;
    uint64_t cueCount = 0;
    bool cuesDirty = false;
    bool fontFailureReported = false;
    std::string fontFailure; // why the packaged face is unusable, if it is
    SubtitleClockSample composedClock;

    // Published state (guarded by mutex).
    Pending pending;
    SubtitleClockSample clock;
    int selected = -1;
    std::string backend = "none";
    std::string degradation;
    SubtitleKey key;
    SubtitleFrame ready;
    uint64_t readySerial = 0;
    uint64_t takenSerial = 0;
    bool hasReady = false;
    // Composed pictures only: the plain /state serial, monotonic across clears.
    uint64_t renderSerial = 0;
    uint64_t staleRejected = 0;
    // The chain counters published under /state (see State::Diagnostics).
    SubtitleIoState ioState;
    uint64_t packetsDecoded = 0;
    uint64_t packetsStaleDropped = 0;
    uint64_t composeAttempts = 0;
    uint64_t composeEmpty = 0;
    size_t cuesActive = 0;
    bool hasCueSpan = false;
    int64_t lastCueStartNs = 0;
    int64_t lastCueEndNs = 0;
    SubtitleError error = SubtitleError::None;
    std::string errorDetail;
    std::vector<std::pair<std::string, std::string>> fonts;
    std::once_flag fontOnce;

    // Declared last so it is destroyed first: the worker must be joined before
    // the state it touches is gone.
    std::jthread thread;
};

SubtitleService::SubtitleService(MediaIo& io) : SubtitleService(io, Config{}) {}

SubtitleService::SubtitleService(MediaIo& io, Config cfg)
    : impl_(std::make_unique<Impl>(io, std::move(cfg))) {}

SubtitleService::~SubtitleService() = default;

bool SubtitleService::select(AttemptKey key, const StreamInfo& stream, SelectionResult& result) {
    return impl_->admitSelection(key, stream, result);
}

bool SubtitleService::disable(AttemptKey key, SelectionResult& result) {
    return impl_->admitDisable(key, result);
}

bool SubtitleService::addFont(const std::string& name, const std::string& data,
                              SubtitleError& error) {
    return impl_->admitFont(name, data, error);
}

void SubtitleService::setClock(const SubtitleClockSample& sample) { impl_->setClock(sample); }

bool SubtitleService::takeFrame(SubtitleFrame& out) { return impl_->takeFrame(out); }

SubtitleFrame SubtitleService::frame() const { return impl_->currentFrame(); }

SubtitleService::State SubtitleService::state() const { return impl_->currentState(); }

bool SubtitleService::stop() { return impl_->shutdown(); }

std::string subtitleStateJson(const SubtitleService::State& state) {
    nlohmann::json out;
    out["selected"] = state.selected >= 0 ? nlohmann::json(state.selected) : nlohmann::json(nullptr);
    out["backend"] = state.backend;
    out["revision"] = state.revision;
    out["clockNs"] = state.clock.hasPresentation ? nlohmann::json(state.clock.presentationNs)
                                                 : nlohmann::json(nullptr);
    out["cueStartNs"] = state.visible ? nlohmann::json(state.cueStartNs) : nlohmann::json(nullptr);
    out["cueEndNs"] = state.visible ? nlohmann::json(state.cueEndNs) : nlohmann::json(nullptr);
    out["visible"] = state.visible;
    // No rect without a picture: an invisible overlay has no placement.
    out["rect"] = state.visible
                      ? nlohmann::json{{"x", state.x}, {"y", state.y}, {"w", state.width},
                                       {"h", state.height}}
                      : nlohmann::json(nullptr);
    out["renderSerial"] = state.renderSerial;
    out["staleRejected"] = state.staleRejected;
    // The chain, counted separately: a zero here is a fact (nothing was read,
    // decoded or composed), never a missing field.
    const SubtitleService::State::Diagnostics& d = state.diagnostics;
    out["diagnostics"] = {
        {"packetsRead", d.packetsRead},
        {"packetsPushed", d.packetsPushed},
        {"packetsDroppedStale", d.packetsDroppedStale},
        {"packetsDecoded", d.packetsDecoded},
        {"cuesActive", d.cuesActive},
        {"composeAttempts", d.composeAttempts},
        {"composeEmpty", d.composeEmpty},
        {"fontLoaded", d.fontLoaded},
        {"lastCueStartNs", d.hasCueSpan ? nlohmann::json(d.lastCueStartNs)
                                        : nlohmann::json(nullptr)},
        {"lastCueEndNs", d.hasCueSpan ? nlohmann::json(d.lastCueEndNs) : nlohmann::json(nullptr)},
    };
    out["degradation"] = state.degradation.empty() ? nlohmann::json(nullptr)
                                                   : nlohmann::json(state.degradation);
    out["error"] = state.error == SubtitleError::None ? nlohmann::json(nullptr)
                                                     : nlohmann::json(subtitleErrorName(state.error));
    return out.dump();
}

} // namespace player
