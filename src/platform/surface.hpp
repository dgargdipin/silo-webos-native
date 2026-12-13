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
#include "ui/paint.hpp"

namespace platform {

// Known clear color (Task 5 frame assert). Duplicated in
// tools/tv_assert_frame.py — keep the two in sync.
inline constexpr uint8_t kClearR = 0x12;
inline constexpr uint8_t kClearG = 0x34;
inline constexpr uint8_t kClearB = 0x56;

inline constexpr const char* kAppId = "dev.ether.silowebos.native";

// Wayland surface + EGL/GLES2 context (hello frame, M0 Task 5).
// Cross-compile only (TARGET_WEBOS): host builds skip the .cpp, this
// header stays EGL-free so host code can include it.
class Surface {
public:
    bool init(const std::string& versionText);
    void drawFrame(); // clear + version text quad + swap
    // Split render/present so capture can run before swap (Task 5).
    bool renderFrame(); // existing hello render + subtitle overlay, no swap
    bool renderFrame(std::span<const ui::PaintRect> paint); // shell paint + overlay
    // Production playback: transparent clear + overlay only. The hello/version
    // texture must never be composited over the exported video plane.
    bool renderFramePlayback();
    void presentFrame(); // eglSwapBuffers + present timing
    // Render (no swap) and read back the frame as an in-memory PNG.
    // Shared with the debug server /screenshot (Task 5 skeleton, Task 6).
    bool captureFramePNG(std::string& pngOut);
    void dispatchEvents(int timeoutMs); // pump Wayland events up to timeout
    // Wayland keyboard -> semantic keys (evdev codes, OK hold timing).
    void setRemoteKeyHandler(std::function<void(ui::RemoteKey)> handler);
    void onEvdevKey(uint32_t evdevCode, bool pressed, ui::FrameTime now, uint32_t seatId = 0);
    void resetRemoteInput();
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
    uint32_t keyMaskUsed() const { return keyMaskUsed_; } // 0xFFFFFFFF = protocol default
    bool keyboardPresent() const { return keyboardCount_.load() > 0; }
    // M1 overlay: RGBA bitmap quad at pixel rect (GLES layer above the
    // exported video plane). Thread-safe setters; upload happens in render().
    void setOverlay(const std::vector<uint8_t>& rgba, int w, int h, int xPx, int yPx);
    void clearOverlay();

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

private:
    bool render(); // clear + text quad + overlay, no swap
    bool renderInternal(bool drawVersionText);
    void drawOverlayQuad(); // assumes the text program/blend are set up by caller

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
    std::mutex keyMutex_;
    std::function<void(ui::RemoteKey)> remoteKeyHandler_;

    // Opaque impl handles (wl_display* etc.) kept as void* so the
    // header needs no Wayland/EGL headers.
    void* display_ = nullptr;
    void* eglDisplay_ = nullptr;
    void* eglSurface_ = nullptr;
    void* eglContext_ = nullptr;
    void* eglWindow_ = nullptr;
    void* wlSurface_ = nullptr;
    void* compositor_ = nullptr;
    void* exported_ = nullptr;
    void* shellPainter_ = nullptr; // GlesShellPainter* (device only)
    std::vector<ui::PaintRect> lastPaint_;
    bool hasLastPaint_ = false;
    mutable std::mutex exportedMutex_;
    std::string exportedWindowId_;
    std::atomic<bool> exportedReady_{false};
    unsigned int textTexture_ = 0;
    unsigned int overlayTexture_ = 0;
    mutable std::mutex overlayMutex_;
    std::vector<uint8_t> overlayPixels_;
    int overlayW_ = 0, overlayH_ = 0, overlayX_ = 0, overlayY_ = 0;
    bool overlayPresent_ = false;
    unsigned int program_ = 0;
    int textW_ = 0;
    int textH_ = 0;
    std::vector<uint8_t> textPixels_;
};

} // namespace platform
