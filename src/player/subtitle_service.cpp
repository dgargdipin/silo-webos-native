#include "player/subtitle_service.hpp"

#include <algorithm>
#include <atomic>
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
            const std::filesystem::path primaryPath(facePath);
            const std::string name = primaryPath.filename().string();
            std::vector<std::pair<std::string, std::string>> loaded;
            loaded.emplace_back(name, std::move(data));
            // Also register sibling style faces (e.g. DejaVuSans-Bold.ttf,
            // Oblique, BoldOblique) so libass uses true bold/italic faces
            // whenever bundled alongside the primary face.
            const std::filesystem::path dir = primaryPath.parent_path();
            const std::string stem = primaryPath.stem().string();
            const std::string ext = primaryPath.extension().string();
            for (const char* suffix : {"-Bold", "-Oblique", "-Italic", "-BoldOblique", "-BoldItalic"}) {
                const std::filesystem::path sibling = dir / (stem + suffix + ext);
                std::error_code sec;
                const auto ssz = std::filesystem::file_size(sibling, sec);
                if (sec || ssz == 0 || ssz > cfg.maxFontBytes) continue;
                std::ifstream sfile(sibling, std::ios::binary);
                if (!sfile) continue;
                std::string sdata((std::istreambuf_iterator<char>(sfile)),
                                  std::istreambuf_iterator<char>());
                if (!sdata.empty()) loaded.emplace_back(sibling.filename().string(), std::move(sdata));
            }
            std::lock_guard<std::mutex> lock(mutex);
            for (auto& item : loaded) {
                if (fonts.size() < cfg.maxFonts) fonts.push_back(std::move(item));
            }
        });
    }

    // One admitted selection, as the worker installs it.
    struct Pending {
        bool has = false;
        AttemptKey attempt;
        StreamInfo stream;
        bool off = false;
        // The selection committed before this one: still the applied track until
        // this install is ready, and put back on the producer when it is not.
        bool hasPrevious = false;
        int previousIndex = -1;
        StreamInfo previousStream;
        // This entry puts a previous selection back after a refused one: it gets
        // exactly one attempt, so a failing track cannot loop.
        bool restoring = false;
        // The admission this install belongs to: a newer one supersedes it and
        // nothing of the older one is published.
        uint64_t admission = 0;
    };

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
            // Admitted, not applied: the worker installs this on a candidate of
            // its own and commits it only when the decoder, the face and the
            // renderer are ready. Until then `selected` stays the track that is
            // actually running.
            ++admissionSerial;
            pending = Pending{};
            pending.has = true;
            pending.attempt = attemptKey;
            pending.stream = stream;
            pending.hasPrevious = selected >= 0;
            pending.previousIndex = selected;
            pending.previousStream = committedStream;
            pending.admission = admissionSerial;
            installing = stream.index;
            // The producer advanced the lane's identity at admission, so a cue
            // of the previous identity is stale from this instant on.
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
            // Off supersedes any install in flight, and it withdraws the pixels
            // here rather than on the worker's next wake.
            ++admissionSerial;
            pending = Pending{};
            pending.has = true;
            pending.off = true;
            pending.attempt = attemptKey;
            pending.admission = admissionSerial;
            selected = -1;
            installing = -1;
            backend = "none";
            degradation.clear();
            styleControlsSupported = false;
            styleControlsReason = "No subtitle track selected";
            // Off is a state, not a failure: the previous track's error is not
            // this one's.
            error = SubtitleError::None;
            errorDetail.clear();
            key = ios.key;
            committedStream = StreamInfo{};
            // A render already in flight must not put the cue back after this
            // call withdrew it.
            ++withdrawals;
            publishClearedLocked();
        }
        cv.notify_all();
        result.applied = -1;
        result.appliedKnown = true;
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

    bool requestControls(const SubtitleControls& next) {
        SubtitleControls normalized = next;
        normalized.normalize();
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (normalized == controls) return true;
            controls = normalized;
            controlsDirty = true;
        }
        cv.notify_all();
        return true;
    }

    void applyPendingControls() {
        SubtitleControls target;
        bool changed = false;
        {
            std::lock_guard<std::mutex> lock(mutex);
            target = controls;
            changed = controlsDirty || !(target == appliedControls);
            controlsDirty = false;
        }
        if (!changed) return;
        if (!(target == appliedControls)) {
            if (compositor.isOpen()) {
                compositor.setControls(target);
                composedClock.hasPresentation = false;
            }
            appliedControls = target;
        }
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

    // Seek / off: the pixels go away on this call. The withdrawal epoch makes a
    // render that is already in flight drop its frame instead of publishing the
    // cue again a moment later.
    void withdraw() {
        std::lock_guard<std::mutex> lock(mutex);
        ++withdrawals;
        publishClearedLocked();
    }

    void present(uint64_t renderSerial) {
        std::lock_guard<std::mutex> lock(mutex);
        presentedSerial = renderSerial;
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
        out.installing = installing;
        out.revision = key.revision;
        out.key = key;
        out.clock = clock;
        // Visible is the display's fact, not the worker's: a composed picture is
        // only on screen once the display owner took that very serial.
        out.visible = ready.visible && ready.renderSerial == presentedSerial;
        out.renderSerial = ready.renderSerial;
        out.presentedSerial = presentedSerial;
        out.x = ready.x;
        out.y = ready.y;
        out.width = ready.width;
        out.height = ready.height;
        out.cueStartNs = out.visible ? ready.cueStartMs * 1000000 : 0;
        out.cueEndNs = out.visible ? ready.cueEndMs * 1000000 : 0;
        out.staleRejected = staleRejected;
        out.controls = controls;
        out.styleControlsSupported = styleControlsSupported;
        out.styleControlsReason = styleControlsReason;
        out.cues = cueCount.load(std::memory_order_relaxed);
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
                            [&] { return stopping || pending.has || controlsDirty; });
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
        applyPendingControls();
        syncSelection();
        syncIdentity();
        drainCues();
        compose();
    }

    // A command admitted by the frame thread becomes the worker's track: the
    // decoder is opened, the face read, the compositor configured and the track
    // created ON A CANDIDATE here, so no codec, font layout or libass call
    // happens on the frame thread and a selection that is not ready yet cannot
    // take the running one down with it.
    void syncSelection() {
        Pending taken;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (!pending.has) return;
            taken = pending;
            pending = Pending{};
        }
        if (taken.off) {
            installOff();
            return;
        }
        auto decoderCandidate = std::make_unique<SubtitleDecoder>();
        std::string detail;
        if (!decoderCandidate->open(taken.stream, detail)) {
            failedInstall(taken, SubtitleError::NoDecoder,
                          "subtitle decoder unavailable: " + detail);
            return;
        }
        ensureDefaultFont();
        const bool bitmap = decoderCandidate->isBitmapCodec();
        // The layout canvas is the display surface, not the video: libass
        // positions cues, scales fonts and applies margins against it, so a
        // 320x180 video on a 1080p panel still lands bottom-centre at a
        // readable size. An unobserved display falls back to the routed video
        // and is published, never a silent thumbnail layout.
        const bool displayKnown = cfg.displayWidth > 0 && cfg.displayHeight > 0;
        SubtitleCompositor candidate;
        SubtitleError error = SubtitleError::None;
        SubtitleCompositor::Config cc;
        if (displayKnown) {
            cc.canvasWidth = cfg.displayWidth;
            cc.canvasHeight = cfg.displayHeight;
        } else if (cfg.videoWidth > 0 && cfg.videoHeight > 0) {
            cc.canvasWidth = cfg.videoWidth;
            cc.canvasHeight = cfg.videoHeight;
        }
        cc.sourceWidth = taken.stream.width > 0 ? taken.stream.width : cc.canvasWidth;
        cc.sourceHeight = taken.stream.height > 0 ? taken.stream.height : cc.canvasHeight;
        if (!candidate.open(cc, error, detail)) {
            failedInstall(taken, error, detail);
            return;
        }
        SubtitleControls selectionControls;
        {
            std::lock_guard<std::mutex> lock(mutex);
            selectionControls = controls;
        }
        candidate.setControls(selectionControls);
        // A header this layer could not parse is published with the selection it
        // belongs to, never dropped: the track is drawn with the built-in style
        // and says why.
        SubtitleError headerError = SubtitleError::None;
        std::string headerDetail;
        std::vector<std::pair<std::string, std::string>> attachments;
        {
            std::lock_guard<std::mutex> lock(mutex);
            attachments = fonts;
        }
        for (const auto& font : attachments) candidate.addFont(font.first, font.second);
        // A text cue with no face at all draws nothing: that is a track that is
        // not ready, not a selection to claim and leave silent.
        bool styled = false;
        if (!bitmap) {
            const bool haveFace =
                hasEmbeddedFonts(taken.stream.extradata, cfg.maxCodecPrivateBytes) ||
                !attachments.empty();
            if (!haveFace) {
                failedInstall(taken, SubtitleError::NoFont,
                              fontFailure.empty() ? std::string("no subtitle font available")
                                                  : fontFailure);
                return;
            }
            // Styled text comes from the stream's own header: fonts, sizes,
            // colours, outlines, positioning and karaoke timings are libass's,
            // not ours. A header beyond the bound is not a track this layer can
            // read at all, so it is refused; one it merely cannot parse is drawn
            // with the built-in style and the reason is published.
            const bool isAssHeader =
                taken.stream.codecName == "ass" || taken.stream.codecName == "ssa";
            if (!taken.stream.extradata.empty() && isAssHeader) {
                if (taken.stream.extradata.size() > cfg.maxCodecPrivateBytes) {
                    failedInstall(taken, SubtitleError::Oversized,
                                  "subtitle header is " +
                                      std::to_string(taken.stream.extradata.size()) + " bytes");
                    return;
                }
                if (!candidate.processCodecPrivate(taken.stream.extradata, error, detail)) {
                    headerError = error;
                    headerDetail = detail;
                } else {
                    styled = true;
                }
            }
        }
        // The lane's identity is read once, here, and the whole commit is one
        // locked check-and-publish: a replacement selection admitted while the
        // candidate was opening supersedes this install instead of having the
        // older one publish its backend under the newer identity.
        const SubtitleIoState ios = io.subtitleState();
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (taken.admission != admissionSerial) return;
            key = ios.key;
            selected = taken.stream.index;
            installing = -1;
            backend = bitmap ? "bitmap" : "ass";
            // A text track that carries no script of its own (an external SRT or
            // WebVTT) has no styling to honour: it is drawn with the built-in
            // style, and that substitution is published instead of looking
            // authored. A canvas that had to fall back to the video is the same
            // kind of fact and is published beside it.
            degradation.clear();
            if (!bitmap && !styled) degradation = "built_in_style";
            if (bitmap) {
                styleControlsSupported = false;
                styleControlsReason = "Bitmap subtitles have authored pixels";
            } else if (styled) {
                styleControlsSupported = false;
                styleControlsReason = "Authored ASS styling is preserved";
            } else {
                styleControlsSupported = true;
                styleControlsReason.clear();
            }
            if (!displayKnown) {
                if (!degradation.empty()) degradation += ',';
                degradation += "display_canvas_unknown";
            }
            // A restored previous selection keeps the reason the refused one
            // published: putting the old track back does not retract it.
            if (!taken.restoring) {
                error = headerError;
                errorDetail = headerDetail;
            }
            cuesActive = 0;
            committedStream = taken.stream;
        }
        decoder = std::move(decoderCandidate);
        compositor = std::move(candidate);
        {
            std::lock_guard<std::mutex> lock(mutex);
            appliedControls = selectionControls;
            controlsDirty = false;
        }
        cueCount.store(0, std::memory_order_relaxed);
        stream = taken.stream;
        hasStream = true;
        fontFailureReported = false;
        // The producer replayed its cue window for this selection: compose it at
        // once instead of waiting for the clock to move.
        cuesDirty = true;
        publishCleared();
    }

    // Off: the worker-owned track is dropped, and the pixels were already
    // withdrawn by admitDisable on the caller's thread.
    void installOff() {
        dropTrack();
        {
            std::lock_guard<std::mutex> lock(mutex);
            styleControlsSupported = false;
            styleControlsReason = "No subtitle track selected";
        }
        publishCleared();
    }

    // Worker-owned teardown of the installed track: the compositor, the decoder
    // and the cue history belong to this thread alone.
    void dropTrack() {
        compositor.flush();
        decoder.reset();
        hasStream = false;
        stream = StreamInfo{};
        cueCount.store(0, std::memory_order_relaxed);
        cuesDirty = false;
        std::lock_guard<std::mutex> lock(mutex);
        cuesActive = 0;
    }

    // A candidate that is not ready: the committed selection keeps running and
    // the producer is asked for the previous track again, because the lane moved
    // to the refused stream at admission. One restore per refused selection,
    // never a loop: a restore that fails ends in an honest "off".
    void failedInstall(const Pending& taken, SubtitleError kind, const std::string& detail) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (taken.admission != admissionSerial) return; // superseded: say nothing
            installing = -1;
            error = kind;
            errorDetail = detail;
        }
        if (taken.restoring || !taken.hasPrevious) {
            commitOff(kind, detail);
            return;
        }
        if (!io.selectSubtitle(taken.attempt, taken.previousIndex)) {
            commitOff(kind,
                      detail + "; the previous subtitle track could not be restored");
            return;
        }
        const SubtitleIoState ios = io.subtitleState();
        std::lock_guard<std::mutex> lock(mutex);
        if (taken.admission != admissionSerial) return;
        pending = Pending{};
        pending.has = true;
        pending.attempt = taken.attempt;
        pending.stream = taken.previousStream;
        pending.restoring = true;
        pending.admission = taken.admission;
        installing = taken.previousIndex;
        key = ios.key;
    }

    // Nothing is installed and nothing is applied: the honest state after a
    // selection failed and the track it replaced cannot be put back.
    void commitOff(SubtitleError kind, const std::string& detail) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            selected = -1;
            installing = -1;
            backend = "none";
            degradation.clear();
            styleControlsSupported = false;
            styleControlsReason = "No subtitle track selected";
            error = kind;
            errorDetail = detail;
            committedStream = StreamInfo{};
            ++withdrawals;
            publishClearedLocked();
        }
        dropTrack();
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
        cueCount.store(0, std::memory_order_relaxed);
        {
            std::lock_guard<std::mutex> lock(mutex);
            cuesActive = 0;
        }
        cuesDirty = false;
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
            // Rotate before accepting the next cue. A flush after insertion
            // used to drop the very first line of every new history window.
            const auto makeRoom = [&] {
                if (cueCount.load(std::memory_order_relaxed) >= cfg.maxCues) {
                    compositor.flush();
                    cueCount.store(0, std::memory_order_relaxed);
                }
            };
            for (const SubtitleTextChunk& chunk : decoded.text) {
                if (chunk.ass.size() > cfg.maxChunkBytes) {
                    publishError(SubtitleError::Oversized,
                                 "text cue of " + std::to_string(chunk.ass.size()) + " bytes");
                    continue;
                }
                SubtitleError error = SubtitleError::None;
                std::string detail;
                makeRoom();
                if (!compositor.addTextChunk(chunk, error, detail)) {
                    // A styled cue this build cannot render is a visible error,
                    // never silently plain: libass owns the presentation.
                    publishError(error, detail);
                    continue;
                }
                cueCount.fetch_add(1, std::memory_order_relaxed);
                cuesDirty = true;
            }
            if (decoded.clearsBitmap || decoded.replacesBitmap) {
                compositor.endBitmapCuesAt(decoded.clearMs);
                cuesDirty = true;
            }
            for (const SubtitleBitmapRect& rect : decoded.bitmaps) {
                SubtitleError error = SubtitleError::None;
                std::string detail;
                makeRoom();
                if (!compositor.addBitmapCue(rect, error, detail)) {
                    publishError(error, detail);
                    continue;
                }
                cueCount.fetch_add(1, std::memory_order_relaxed);
                cuesDirty = true;
            }

        }
    }

    // Compose when the clock moved: the sample is the only thing a frame may
    // be composed at, so a paused clock literally freezes the overlay.
    void compose() {
        SubtitleClockSample sample;
        SubtitleKey captured;
        uint64_t withdrawal = 0;
        {
            std::lock_guard<std::mutex> lock(mutex);
            sample = clock;
            // The identity the picture belongs to is taken BEFORE the render:
            // a render that started before a seek can never be published under
            // the identity that seek installed.
            captured = key;
            // A withdrawal (seek, off) during the render drops it: the caller has
            // already taken the pixels away and must not see them come back.
            withdrawal = withdrawals;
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
        if (!(captured == key) || withdrawal != withdrawals) {
            // The identity moved (or the pixels were withdrawn) while this frame
            // was being composed: it shows a picture that is already gone, so it
            // is dropped rather than published (the identity change and the
            // withdrawal each published their own cleared frame).
            ++staleRejected;
            cuesDirty = true;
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
        publishClearedLocked();
    }

    void publishClearedLocked() {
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
    // The cue history the compositor holds. ONE owner: the worker is the only
    // writer (it owns the compositor this counts); the frame thread only loads
    // it. Atomic so a reader can never see a torn or reordered value; relaxed
    // because the count is published evidence, never a synchronization point.
    std::atomic<uint64_t> cueCount{0};
    bool cuesDirty = false;
    bool fontFailureReported = false;
    // Why the packaged face is unusable: written by the worker on the install
    // path and read by it on the same path, never by the frame thread.
    std::string fontFailure;
    SubtitleClockSample composedClock;

    // Published state (guarded by mutex).
    Pending pending;
    // Bumped by every admission and every disable: the install that belongs to
    // an older one never publishes.
    uint64_t admissionSerial = 0;
    // Bumped whenever the pixels are withdrawn (seek, off, failure): a render in
    // flight compares it and drops its frame.
    uint64_t withdrawals = 0;
    SubtitleClockSample clock;
    int selected = -1;
    // The stream an install in flight is for (-1 = none): `selected` never moves
    // before the install is ready, this says what is being installed.
    int installing = -1;
    // The committed selection's stream, kept so a refused selection can put the
    // producer back on the track that is still applied.
    StreamInfo committedStream;
    std::string backend = "none";
    std::string degradation;
    SubtitleKey key;
    // P0-9 requested controls (published immediately) and the snapshot last
    // handed to the compositor (worker-owned).
    SubtitleControls controls;
    SubtitleControls appliedControls;
    bool controlsDirty = false;
    bool styleControlsSupported = false;
    std::string styleControlsReason = "No subtitle track selected";
    SubtitleFrame ready;
    uint64_t readySerial = 0;
    uint64_t takenSerial = 0;
    bool hasReady = false;
    // Composed pictures only: the plain /state serial, monotonic across clears.
    uint64_t renderSerial = 0;
    // The serial the display path accepted for drawing: `visible` is only
    // published for a picture it took.
    uint64_t presentedSerial = 0;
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

bool SubtitleService::setControls(const SubtitleControls& controls) {
    return impl_->requestControls(controls);
}

void SubtitleService::withdraw() { impl_->withdraw(); }

void SubtitleService::present(uint64_t renderSerial) { impl_->present(renderSerial); }

bool SubtitleService::takeFrame(SubtitleFrame& out) { return impl_->takeFrame(out); }

SubtitleFrame SubtitleService::frame() const { return impl_->currentFrame(); }

SubtitleService::State SubtitleService::state() const { return impl_->currentState(); }

bool SubtitleService::stop() { return impl_->shutdown(); }

std::string subtitleStateJson(const SubtitleService::State& state) {
    nlohmann::json out;
    out["selected"] = state.selected >= 0 ? nlohmann::json(state.selected) : nlohmann::json(nullptr);
    out["backend"] = state.backend;
    out["installing"] = state.installing >= 0 ? nlohmann::json(state.installing)
                                              : nlohmann::json(nullptr);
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
    // The serial the display path took: equal to renderSerial while a picture is
    // really on screen, behind it when nothing has drawn it yet.
    out["presentedSerial"] = state.presentedSerial;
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
    out["controls"] = {
        {"delayMs", state.controls.delayMs},
        {"sizeIndex", state.controls.sizeIndex},
        {"sizePx", state.controls.sizePx()},
        {"offset", std::string(SubtitleControls::offsetName(state.controls.offset))},
        {"background",
         std::string(SubtitleControls::backgroundName(state.controls.background))},
        {"styleSupported", state.styleControlsSupported},
        {"styleReason",
         state.styleControlsReason.empty() ? nlohmann::json(nullptr)
                                           : nlohmann::json(state.styleControlsReason)},
    };
    out["degradation"] = state.degradation.empty() ? nlohmann::json(nullptr)
                                                   : nlohmann::json(state.degradation);
    out["error"] = state.error == SubtitleError::None ? nlohmann::json(nullptr)
                                                     : nlohmann::json(subtitleErrorName(state.error));
    return out.dump();
}

} // namespace player
