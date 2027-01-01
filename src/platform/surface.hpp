#pragma once

#include <atomic>
#include <functional>
#include <span>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include "platform/remote_input.hpp"
#include "platform/rolling_timing.hpp"
#include "player/subtitle_compositor.hpp" // SubtitleFrame (the composed overlay)
#include "ui/glyph_atlas.hpp"
#include "ui/shell_paint.hpp"
#include "ui/paint.hpp"

namespace platform {

// Known clear color (Task 5 frame assert). Duplicated in
// tools/tv_assert_frame.py — keep the two in sync.
inline constexpr uint8_t kClearR = 0x12;
inline constexpr uint8_t kClearG = 0x34;
inline constexpr uint8_t kClearB = 0x56;

// Playback clears fully transparent so the exported video plane below this
// EGL surface shows through. Wayland composites premultiplied alpha, so a
// zero alpha must carry zero RGB.
inline constexpr uint8_t kPlaybackClearR = 0x00;
inline constexpr uint8_t kPlaybackClearG = 0x00;
inline constexpr uint8_t kPlaybackClearB = 0x00;

inline constexpr const char* kAppId = "dev.ether.silowebos.native";

class GlesShellPainter;

// Which paint path produced the back buffer.
enum class FrameSource { Hello, Shell, Playback };

// What a capture must redraw before reading the back buffer back.
struct CaptureRedraw {
    bool versionText = false;
    std::vector<ui::PaintRect> paint;
    std::vector<ui::GlyphQuad> glyphs; // textured text of the same shell frame
};

// Capture replays the shell paint list (rectangles and glyph quads) and
// re-renders the hello frame. Playback has nothing to redraw: the exported
// video plane cannot be reproduced, and the version texture must never come
// back over it.
inline CaptureRedraw captureRedraw(FrameSource source, std::span<const ui::PaintRect> shellPaint,
                                   std::span<const ui::GlyphQuad> shellGlyphs) {
    switch (source) {
        case FrameSource::Shell:
            return {false, std::vector<ui::PaintRect>(shellPaint.begin(), shellPaint.end()),
                    std::vector<ui::GlyphQuad>(shellGlyphs.begin(), shellGlyphs.end())};
        case FrameSource::Playback: return {};
        case FrameSource::Hello: break;
    }
    return {true, {}, {}};
}

// GL clip-space bounds of a pixel rect on a frameW x frameH canvas (y down).
struct ClipRect {
    float x0, y0, x1, y1;
};
inline ClipRect clipRect(int x, int y, int w, int h, int frameW, int frameH) {
    return {-1.0f + 2.0f * x / frameW, 1.0f - 2.0f * (y + h) / frameH,
            -1.0f + 2.0f * (x + w) / frameW, 1.0f - 2.0f * y / frameH};
}

// A composed subtitle overlay is uploaded once per identity and render serial:
// the pixels a serial already put in the texture are what the quad draws, so a
// paused overlay (a frozen clock) costs no upload. Serial 0 means nothing was
// composed, and a serial that repeats under another identity (a new attempt
// numbers its pictures from its own first one) is never the same picture.
inline bool subtitleUploadNeeded(const player::SubtitleKey& uploadedKey, uint64_t uploadedSerial,
                                 const player::SubtitleKey& key, uint64_t renderSerial) {
    if (renderSerial == 0) return false;
    return renderSerial != uploadedSerial || !(key == uploadedKey);
}

// Wayland surface + EGL/GLES2 context (hello frame, M0 Task 5).
// Cross-compile only (TARGET_WEBOS): host builds skip the .cpp, this
// header stays EGL-free so host code can include it.
class Surface {
public:
    ~Surface();
    bool init(const std::string& versionText);
    void drawFrame(); // clear + version text quad + swap
    // Split render/present so capture can run before swap (Task 5).
    bool renderFrame(); // existing hello render + subtitle overlay, no swap
    bool renderFrame(std::span<const ui::PaintRect> paint); // shell paint + overlay
    // Production text: the atlas sheet is uploaded once per revision and every
    // text run is drawn as textured quads instead of per-pixel rectangles.
    void setGlyphSource(const ui::GlyphAtlas* atlas) { glyphAtlas_ = atlas; }
    bool renderFrame(std::span<const ui::PaintRect> paint,
                     std::span<const ui::GlyphQuad> glyphs);
    // Production playback: transparent clear + overlay only. The hello/version
    // texture must never be composited over the exported video plane.
    bool renderFramePlayback();
    // Playback composite with UI overlay rects between the video plane and the
    // subtitle overlay (bounded entry for later HUD work).
    bool renderFramePlayback(std::span<const ui::PaintRect> paint);
    bool renderFramePlayback(std::span<const ui::PaintRect> paint,
                             std::span<const ui::GlyphQuad> glyphs);
    void presentFrame(); // eglSwapBuffers + present timing
    // Render (no swap) and read back the frame as an in-memory PNG.
    // Shared with the debug server /screenshot (Task 5 skeleton, Task 6).
    bool captureFramePNG(std::string& pngOut);
    void dispatchEvents(int timeoutMs); // pump Wayland events up to timeout
    // Wait until the compositor's wl_surface_frame callback signals the next
    // vsync (bounded by maxWaitMs), draining input events while waiting so each
    // frame starts right at vsync with 1-frame latency and zero glClear stall.
    void waitForVSync(int maxWaitMs);
    void onFrameDone(void* callback);
    // Wayland keyboard -> semantic keys (evdev codes, OK hold timing).
    void setRemoteKeyHandler(std::function<void(ui::RemoteKey)> handler);
    void onEvdevKey(uint32_t evdevCode, bool pressed, ui::FrameTime now, uint32_t seatId = 0);
    void resetRemoteInput();
    // LG webOS Wayland IME (text_model_factory): enables both the native TV
    // virtual keyboard and Magic Remote voice dictation into Search.
    void setImeHandlers(std::function<void(std::string)> onCommit,
                        std::function<void()> onBackspace,
                        std::function<void()> onSubmit,
                        std::function<void()> onPanelHidden = nullptr);
    void syncImeState(bool active, bool showPanel, const std::string& currentText = {});
    bool showImePanel(const std::string& currentText = {});
    void deactivateIme();
    bool imeAvailable() const { return textModel_ != nullptr; }
    bool imePanelVisible() const { return imePanelVisible_; }
    void onImeCommit(const char* text);
    void onImeDeleteSurrounding(int32_t index, uint32_t length);
    void onImeKeysym(uint32_t sym, uint32_t state);
    void onImePanelState(uint32_t state);
    // Native webOS shell Close callback. Invoked from Wayland dispatch on the
    // frame thread with the same non-blocking contract as a platform callback:
    // the handler records the close request and returns; it never joins
    // workers or destroys GL/Wayland objects in the callback.
    void setCloseHandler(std::function<void()> handler);
    // Fatal display loss (EGL context/surface loss or Wayland connection
    // failure): same callback contract. Atomic/once; pollable via displayLost().
    void setFatalDisplayHandler(std::function<void()> handler);
    bool displayLost() const { return displayLost_.load(); }
    bool renderingStopped() const { return renderingStopped_.load(); }
    bool closed() const { return closed_; }
    // Deterministic, idempotent destruction/close. Stages are exposed so
    // PlatformClose can order them after the media/export binding: stop
    // rendering, release media/export binding, GL while current, EGL, Wayland
    // objects, best-effort flush, disconnect. Safe after partial init.
    void close();
    void stopRendering();
    void releaseMediaBinding();
    void releaseGlResources();
    void destroyEglResources();
    void destroyWaylandObjects();
    void flushDisplay();
    void disconnectDisplay();
    // Wayland callback entry (also usable by the dispatch listener).
    void onNativeClose();
    // Diagnostics for /state: what the compositor actually delivered.
    void onKeyboardEnter(void* wlSurface);
    void onKeyboardLeave(void* wlSurface);
    void onSeatKeyboard(bool present);
    void onSeatBound();
    uint64_t rawKeyEvents() const { return rawKeyEvents_.load(); }
    uint64_t semanticKeyEvents() const { return semanticKeyEvents_.load(); }
    uint64_t keyboardEnters() const { return keyboardEnters_.load(); }
    uint64_t keyboardLeaves() const { return keyboardLeaves_.load(); }
    uint64_t keyboardOtherSurface() const { return keyboardOtherSurface_.load(); }
    uint64_t seatCount() const { return seatCount_.load(); }
    uint64_t keyboardCount() const { return keyboardCount_.load(); }
    uint32_t lastKeySeat() const { return lastKeySeat_.load(); }
    // The last raw evdev codes the compositor delivered, newest first, and how
    // many of each. A key the app never acted on can then be identified on the
    // device without guessing which code the remote actually sends.
    std::vector<uint32_t> recentRawCodes() const;
    uint32_t keyMaskUsed() const { return keyMaskUsed_; } // 0xFFFFFFFF = protocol default
    bool keyboardPresent() const { return keyboardCount_.load() > 0; }
    // M1 overlay: RGBA bitmap quad at pixel rect (GLES layer above the
    // exported video plane). Thread-safe setters; upload happens in render().
    void setOverlay(const std::vector<uint8_t>& rgba, int w, int h, int xPx, int yPx);
    void clearOverlay();
    // Playback subtitle overlay (SubtitleService's composed frame): drawn above
    // the exported video plane and below the HUD, at most one quad per frame,
    // and uploaded only when the render serial changes. The quad is drawn at the
    // frame's own canvas rect with no further scaling, so the compositor's
    // canvas is the surface (the display), not the video. An invisible frame
    // withdraws the quad at once, so a seek or "off" clears immediately instead
    // of leaving the previous cue on the new picture. Thread-safe: the frame
    // thread calls it, render() uploads.
    void setSubtitleFrame(const player::SubtitleFrame& frame);
    // Target upward lift (px) so captions glide smoothly above the open HUD.
    void setSubtitleLiftPx(int liftPx);

    int width() const { return width_; }
    int height() const { return height_; }
    // Atomic: read from the debug-server thread (Task 6 state provider).
    uint64_t frames() const { return frames_.load(); }
    uint64_t presentErrors() const { return presentErrors_.load(); }
    // Frame-generation observability (/state): rolling render/swap ms.
    RollingTiming::Snapshot renderTiming() const { return renderTiming_.snapshot(); }
    RollingTiming::Snapshot swapTiming() const { return swapTiming_.snapshot(); }

    // Exported video plane (M1): wl_webos_foreign video_object assigned
    // during init; windowId feeds the Starfish Load payload.
    bool exportedReady() const { return exportedReady_.load(); }
    std::string exportedWindowId() const;
    // Foreign-protocol callback entry (called on the Wayland dispatch
    // thread with the assigned window id).
    void onExportedWindowId(const char* windowId, uint32_t exportedType);
    // Updates the exported video plane's letterboxed/pillarboxed destination
    // rectangle to preserve the video's display aspect ratio. Pass (0, 0) to
    // reset back to full surface.
    void setVideoAspect(int videoWidth, int videoHeight);

private:
    void handleFatalDisplay(const char* where);
    bool render(); // clear + text quad + overlay, no swap
    GlesShellPainter* shellPainter(); // lazily created device painter
    void drawGlyphs(std::span<const ui::GlyphQuad> glyphs); // textured text
    void drawOverlayQuad(); // sets its own program, blend and vertex attribs
    void drawSubtitleQuad(); // same program, its own texture, serial-gated upload

    int width_ = 1920;
    int height_ = 1080;
    std::atomic<uint64_t> frames_{0};
    std::atomic<uint64_t> presentErrors_{0};
    RollingTiming renderTiming_;
    RollingTiming swapTiming_;
    platform::RemoteInput remoteInput_;
    std::atomic<uint64_t> rawKeyEvents_{0};
    std::atomic<uint64_t> semanticKeyEvents_{0};
    std::atomic<uint64_t> keyboardEnters_{0};
    std::atomic<uint64_t> keyboardLeaves_{0};
    std::atomic<uint64_t> keyboardOtherSurface_{0};
    uint32_t keyMaskUsed_ = 0;
    std::atomic<uint64_t> seatCount_{0};
    std::atomic<uint64_t> keyboardCount_{0};
    std::atomic<uint32_t> lastKeySeat_{0};
    // Bounded, lock-free ring of recent evdev codes plus a tiny count table.
    mutable std::mutex codeMutex_;
    std::vector<uint32_t> recentCodes_;
    std::vector<std::pair<uint32_t, uint32_t>> codeCounts_;
    std::mutex keyMutex_;
    std::function<void(ui::RemoteKey)> remoteKeyHandler_;
    std::function<void(std::string)> imeCommitHandler_;
    std::function<void()> imeBackspaceHandler_;
    std::function<void()> imeSubmitHandler_;
    std::function<void()> imePanelHiddenHandler_;
    mutable std::mutex handlerMutex_;
    std::function<void()> closeHandler_;
    std::function<void()> fatalDisplayHandler_;
    std::atomic<bool> renderingStopped_{false};
    std::atomic<bool> displayLost_{false};
    bool closed_ = false;
    bool readPrepared_ = false;
    unsigned int presentErrorRun_ = 0;

    // Opaque impl handles (wl_display* etc.) kept as void* so the
    // header needs no Wayland/EGL headers.
    void* display_ = nullptr;
    void* eglDisplay_ = nullptr;
    void* eglSurface_ = nullptr;
    void* eglContext_ = nullptr;
    void* eglWindow_ = nullptr;
    void* wlSurface_ = nullptr;
    void* frameCallback_ = nullptr;
    bool framePending_ = false;
    void* compositor_ = nullptr;
    void* webosShell_ = nullptr;
    void* webosShellSurface_ = nullptr;
    void* shellSurface_ = nullptr;
    void* exported_ = nullptr;
    void* textModel_ = nullptr;
    void* imeSeat_ = nullptr;
    uint32_t imeSerial_ = 0;
    bool imeActive_ = false;
    bool imePanelVisible_ = false;
    void* shellPainter_ = nullptr; // GlesShellPainter* (device only)
    void* textPainter_ = nullptr; // GlesTextPainter* (device only)
    const ui::GlyphAtlas* glyphAtlas_ = nullptr;
    std::vector<ui::PaintRect> lastPaint_; // shell paint, replayed by capture
    std::vector<ui::GlyphQuad> lastGlyphs_; // shell text, replayed by capture
    FrameSource frameSource_ = FrameSource::Hello;
    mutable std::mutex exportedMutex_;
    std::string exportedWindowId_;
    std::atomic<bool> exportedReady_{false};
    int videoDstX_ = 0;
    int videoDstY_ = 0;
    int videoDstW_ = 0;
    int videoDstH_ = 0;
    int videoAspectW_ = 0;
    int videoAspectH_ = 0;
    unsigned int textTexture_ = 0;
    unsigned int overlayTexture_ = 0;
    mutable std::mutex overlayMutex_;
    std::vector<uint8_t> overlayPixels_;
    int overlayW_ = 0, overlayH_ = 0, overlayX_ = 0, overlayY_ = 0;
    bool overlayPresent_ = false;
    // Subtitle overlay: the newest composed frame plus the serial its texture
    // holds. Both the frame-thread offer and the GL upload run under the mutex.
    mutable std::mutex subtitleMutex_;
    std::vector<uint8_t> subtitlePixels_;
    int subtitleW_ = 0, subtitleH_ = 0, subtitleX_ = 0, subtitleY_ = 0;
    bool subtitlePresent_ = false;
    float subtitleLiftFrom_ = 0.0f;
    float subtitleLiftTo_ = 0.0f;
    std::chrono::steady_clock::time_point subtitleLiftStart_{};
    bool subtitleLiftActive_ = false;
    // The identity and serial of the frame the overlay state describes, and the
    // pair the texture below holds: a picture is drawn only from the texture its
    // own identity uploaded.
    player::SubtitleKey subtitleKey_;
    uint64_t subtitleSerial_ = 0;
    player::SubtitleKey subtitleUploadedKey_;
    uint64_t subtitleUploadedSerial_ = 0;
    unsigned int subtitleTexture_ = 0;
    unsigned int program_ = 0;
    int textW_ = 0;
    int textH_ = 0;
    std::vector<uint8_t> textPixels_;
};

} // namespace platform
