#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "platform/debug_server.hpp"
#include "platform/shell_runtime.hpp"
#include "ui/player_hud.hpp"

namespace platform {

// Platform facts the frame-owned controller cannot observe itself. The
// exported video plane must exist before an attempt may Load into it; the id
// is the window Load is addressed to.
struct WindowState {
    bool ready = false;
    std::string windowId;
};

// One externally initiated command. Physical remote and debug API input both
// become this, so they share one bounded FIFO and one id sequence.
struct AppCommand {
    enum class Kind { Key, AddSource, RemoveSource };
    Kind kind = Kind::Key;
    ui::RemoteKey key = ui::RemoteKey::Enter;
    std::string uri;
};

// Admission of an AppCommand: queued, never applied.
struct CommandAck {
    bool accepted = false;
    std::uint64_t id = 0;
    std::string error;
};

// ShellRuntime owns the command queue semantics (ids, route generations,
// reserved Back capacity, bounded completion retention); Application only
// routes into it, so it publishes the same result type.
using CommandResult = ShellRuntime::CommandResult;

// What the application may ask of one playback attempt. The device binds these
// to media::PlayerSession; a test binds them to a recording stub, so the
// controller itself contains no media, Wayland or EGL call.
struct PlayerBinding {
    enum class OpenState {
        Probing, // result still pending: poll() answers
        Opened,  // the attempt owns the video plane now
        Failed,  // the attempt is over; error says why
    };
    // Admit one attempt into the exported window.
    std::function<OpenState(const std::string& uri, const std::string& windowId,
                            std::string& error)> open;
    // While open() reported Probing: this frame's answer. A late Opened for an
    // abandoned attempt must be stopped by the binding, never revived here.
    std::function<OpenState(std::string& error)> poll;
    std::function<bool(std::string& error)> pause;
    std::function<bool(std::string& error)> resume;
    // Cancel a probing attempt or stop a playing one.
    std::function<bool(std::string& error)> stop;
    std::function<bool(std::int64_t targetNs, std::string& error)> seekTo;
    // True while the attempt exists, probing or playing.
    std::function<bool()> active;
    std::function<ui::PlayerHudModel()> hudModel;
    // The attempt's evidence, live or the retained terminal record.
    std::function<std::string()> evidence;
};

// The frame-owned state /state publishes.
struct AppSnapshot {
    debugapi::State state;
    bool playerOwnsSurface = false;
};

// Frame-owned application service: the one bounded command FIFO for physical
// and debug input, the pending-open lifecycle (window wait, probing, timeout,
// cancellation) and the player's input and transport. The HUD is applied but
// not yet composited: overlay composition stays the current paint path.
class Application {
public:
    static constexpr int kWindowReadyTimeoutMs = 5000;

    // An empty `player` binding means no playback route (headless shell).
    Application(std::unique_ptr<ShellRuntime> shell, PlayerBinding player = {});

    // The only admission path: physical and debug input both land here.
    CommandAck submit(const AppCommand& cmd);
    // Physical remote convenience: the same FIFO, false = queue full.
    bool enqueue(ui::RemoteKey key);
    CommandResult completion(std::uint64_t id) const;
    // Applies at most ShellRuntime::kMaxCommandsPerFrame commands, advances the
    // pending-open lifecycle and refreshes snapshot().
    void step(ui::FrameTime now, const WindowState& window);
    const AppSnapshot& snapshot() const { return snapshot_; }
    // The player overlay while an attempt owns the surface, null otherwise.
    const ui::PlayerHud* hud() const { return hud_.get(); }
    // The list's status line: the player binding reports terminal outcomes
    // through it (playback failures, stop failures, finished).
    void setSourceStatus(const std::string& text) { shell_->setSourceStatus(text); }
    std::vector<ui::PaintRect> paint(ui::FrameTime now, ui::Rgb clear) const;

private:
    enum class Phase {
        Idle,           // the list owns the input
        AwaitingWindow, // pending open, waiting for the exported plane
        Probing,        // attempt admitted, result not yet known
        Playing,
    };
    // Offers one admitted key to the player; false = the screen below owns it.
    bool handleKey(ui::RemoteKey key, ui::FrameTime now);
    void applyKeyToPlayer(ui::RemoteKey key, ui::FrameTime now);
    void beginAttempt(const WindowState& window, ui::FrameTime now);
    void cancelPending(const std::string& status);
    void finishAttempt();
    void refreshSnapshot();

    std::unique_ptr<ShellRuntime> shell_;
    PlayerBinding player_;
    Phase phase_ = Phase::Idle;
    std::string pendingUri_;
    ui::FrameTime pendingAt_{};
    std::unique_ptr<ui::PlayerHud> hud_;
    AppSnapshot snapshot_;
};

} // namespace platform
