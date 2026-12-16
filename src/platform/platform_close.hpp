#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <span>
#include <string>
#include <vector>

// Top-level one-way, idempotent close coordinator (Astra H5).
//
// Home Exit confirmation, native webOS Close and fatal display loss all
// converge on one PlatformClose. The close path is a deterministic state
// machine: it stops admission and callbacks, requests media/network stop,
// persists only the last verified checkpoint, waits within a bounded deadline
// for owning threads (never from inside a platform callback), then releases
// rendering/media bindings before destroying the surface (GL while current,
// EGL, Wayland objects, best-effort flush, disconnect), releases the remaining
// handles and only then breaks the frame loop.
//
// The coordinator is host-testable: its hooks are plain callbacks and its
// clock is injectable. If an owning worker misses the deadline the coordinator
// records incomplete cleanup, does NOT run the remaining destructive stages
// (a live worker may still own those objects), calls `breakFrameLoop` last and
// requires the bounded terminal-exit policy (`terminalExitRequired()`).
namespace platform {

enum class CloseReason : std::uint8_t {
    None,
    HomeExit,
    NativeClose,
    FatalDisplayLoss,
};

enum class CloseState : std::uint8_t {
    Running,
    AwaitingConfirmation, // Home Exit prompt is on screen; app/focus intact
    Closing,              // one-way close in progress
    Closed,               // orderly shutdown completed
    Incomplete,           // owning worker missed the deadline; terminal exit owed
};

enum class CloseStage : std::uint8_t {
    Idle,
    StopAcceptingInputAndJobs,
    FenceLateCallbacks,
    RequestMediaStop,
    PersistVerifiedCheckpoint,
    StopDiagnostics,
    WaitOwningThreads,
    StopRendering,
    ReleaseMediaBinding,
    ReleaseGlResources,
    DestroyEglResources,
    DestroyWaylandObjects,
    FlushDisplay,
    DisconnectDisplay,
    ReleaseHandleState,
    BreakFrameLoop,
    TerminalExit,
};

const char* closeReasonName(CloseReason reason) noexcept;
const char* closeStateName(CloseState state) noexcept;
const char* closeStageName(CloseStage stage) noexcept;

// One candidate observed while preparing the bounded shutdown checkpoint
// write. Only a non-empty identity with an observed, verified position is
// eligible; an unverified or unknown-identity position is never persisted.
struct CloseCheckpointCandidate {
    std::string identity;
    bool hasPosition = false;
    bool positionVerified = false;
    std::int64_t positionNs = 0;
    std::int64_t durationNs = 0;
    std::size_t sourceIndex = 0;
};

struct CloseCheckpoint {
    std::string identity;
    std::int64_t positionNs = 0;
    std::int64_t durationNs = 0;
    std::size_t sourceIndex = 0;
};

// The last verified checkpoint per identity in candidate order. Unverified
// positions and empty identities are ignored; a later verified position for the
// same identity replaces the earlier one, while a later unverified sample does
// not erase the last verified checkpoint.
std::vector<CloseCheckpoint> selectLastVerifiedCheckpoints(
    std::span<const CloseCheckpointCandidate> candidates);

struct CloseOutcome {
    CloseReason reason = CloseReason::None;
    CloseState state = CloseState::Running;
    CloseStage incompleteStage = CloseStage::Idle;
    int64_t elapsedNs = 0;
    bool cleanupComplete = false;
    bool terminalExitRequired = false;
};

// Every hook is optional (an unbound hook is a no-op, and an unbound
// owningThreadsSettled hook is considered settled). Production binds all of
// them; host tests bind fakes. Hooks run on the frame/shutdown thread, never
// from inside a platform callback.
struct CloseHooks {
    // Stop accepting physical/debug input and new jobs/commands.
    std::function<void()> stopAcceptingInputAndJobs;
    // Invalidate/fence late results and callbacks from workers and UI sinks.
    std::function<void()> fenceLateCallbacks;
    // Request player/media/network Stop for the current and ending attempts.
    std::function<void()> requestMediaStop;
    // Persist only the last verified checkpoint; never a watched/failure write.
    std::function<void()> persistVerifiedCheckpoint;
    // Bounded debug-API stop/drain: requestStop is non-blocking (cancels pending
    // captures, closes listener); diagnosticsSettled is a non-blocking poll
    // (no blocking join/handler drain on the frame owner). The global close
    // deadline bounds the wait; a miss records incomplete at StopDiagnostics.
    std::function<void()> requestDiagnosticsStop;
    std::function<bool()> diagnosticsSettled;
    // Request bounded stop of owning workers (state worker, network/catalogue).
    // Media I/O is stopped after its owning sessions finish their teardown.
    std::function<void()> requestOwningThreadsStop;
    // Non-blocking poll: true once every owning thread/session has joined or
    // settled. Must not block on a platform callback's behalf.
    std::function<bool()> owningThreadsSettled;
    // Stop drawing and release the media/export binding BEFORE the surface.
    std::function<void()> stopRendering;
    std::function<void()> releaseMediaBinding;
    // Release GL objects while the context is current, then unbind/destroy
    // owned EGL resources, destroy dependent Wayland objects, best-effort
    // flush without spinning, and disconnect the display.
    std::function<void()> releaseGlResources;
    std::function<void()> destroyEglResources;
    std::function<void()> destroyWaylandObjects;
    std::function<void()> flushDisplay;
    std::function<void()> disconnectDisplay;
    // Release application/handle state after the surface is gone.
    std::function<void()> releaseHandleState;
    // Last step: let the frame loop observe that it may break.
    std::function<void()> breakFrameLoop;
    // Record the final outcome (completed or incomplete) once.
    std::function<void(const CloseOutcome&)> recordOutcome;
};

class PlatformClose {
public:
    // Default bound for the whole shutdown path, including the owning-thread
    // wait; production wires PlayerSession's bounded 1.5 s media close plus
    // pipeline unload and the state worker's bounded drain inside it.
    static constexpr int64_t kDefaultTimeoutNs = 5'000'000'000LL;
    // Exit code used by main when it must take the bounded terminal-exit path
    // because a worker missed the deadline and its owned objects cannot be
    // destroyed safely. Recorded as incomplete before exiting.
    static constexpr int kIncompleteCleanupExitCode = 2;

    using Clock = std::function<int64_t()>; // monotonic nanoseconds

    explicit PlatformClose(Clock clock = {}, int64_t timeoutNs = kDefaultTimeoutNs);

    PlatformClose(const PlatformClose&) = delete;
    PlatformClose& operator=(const PlatformClose&) = delete;

    void setHooks(CloseHooks hooks);

    // Home Exit confirmation flow. Opening is idempotent; Cancel returns to
    // Running with the app/focus untouched; Confirm starts the close exactly
    // once. A platform Close/fatal loss while awaiting confirmation preempts
    // the prompt and starts the one close.
    bool requestHomeExit();
    bool confirmHomeExit();
    bool cancelHomeExit();

    // Native webOS Close / fatal display loss / confirmed Home Exit. Thread-safe
    // and non-blocking: it only records the one-way request and returns, so a
    // platform callback can never block on teardown. Duplicate requests while
    // already closing/closed coalesce and return false.
    bool requestClose(CloseReason reason);

    CloseState state() const;
    CloseReason reason() const;
    CloseStage stage() const;
    bool awaitingConfirmation() const;
    bool closeRequested() const; // Closing or Closed or Incomplete
    bool incomplete() const;
    bool terminalExitRequired() const;
    int terminalExitCode() const;
    CloseOutcome outcome() const;

    // Drive the state machine. Non-blocking while waiting for owning threads:
    // it runs the synchronous stages and polls owningThreadsSettled; callers
    // tick it until Closed or Incomplete. Safe to call when Running/Awaiting.
    void advance();

private:
    bool startCloseLocked(CloseReason reason);
    void finishIncomplete(CloseStage missedStage);

    mutable std::mutex mutex_;
    Clock clock_;
    int64_t timeoutNs_;
    CloseHooks hooks_;
    CloseState state_ = CloseState::Running;
    CloseReason reason_ = CloseReason::None;
    CloseStage stage_ = CloseStage::Idle;
    int64_t startedNs_ = 0;
    int64_t deadlineNs_ = 0;
    bool waitStopRequested_ = false;
    bool diagnosticsStopRequested_ = false;
    bool breakCalled_ = false;
    bool outcomeRecorded_ = false;
    CloseOutcome outcome_;
};

} // namespace platform
