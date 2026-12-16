#include "platform/platform_close.hpp"

#include <chrono>
#include <utility>

namespace platform {
namespace {

int64_t steadyNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

} // namespace

std::vector<CloseCheckpoint> selectLastVerifiedCheckpoints(
    std::span<const CloseCheckpointCandidate> candidates) {
    std::vector<CloseCheckpoint> out;
    for (const CloseCheckpointCandidate& candidate : candidates) {
        if (candidate.identity.empty()) continue;
        if (!candidate.hasPosition || !candidate.positionVerified) continue;
        bool replaced = false;
        for (CloseCheckpoint& existing : out) {
            if (existing.identity != candidate.identity) continue;
            existing.positionNs = candidate.positionNs;
            existing.durationNs = candidate.durationNs;
            existing.sourceIndex = candidate.sourceIndex;
            replaced = true;
            break;
        }
        if (!replaced) {
            out.push_back(CloseCheckpoint{candidate.identity, candidate.positionNs,
                                          candidate.durationNs, candidate.sourceIndex});
        }
    }
    return out;
}

const char* closeReasonName(CloseReason reason) noexcept {
    switch (reason) {
        case CloseReason::None: return "none";
        case CloseReason::HomeExit: return "home_exit";
        case CloseReason::NativeClose: return "native_close";
        case CloseReason::FatalDisplayLoss: return "fatal_display_loss";
    }
    return "none";
}

const char* closeStateName(CloseState state) noexcept {
    switch (state) {
        case CloseState::Running: return "running";
        case CloseState::AwaitingConfirmation: return "awaiting_confirmation";
        case CloseState::Closing: return "closing";
        case CloseState::Closed: return "closed";
        case CloseState::Incomplete: return "incomplete";
    }
    return "running";
}

const char* closeStageName(CloseStage stage) noexcept {
    switch (stage) {
        case CloseStage::Idle: return "idle";
        case CloseStage::StopAcceptingInputAndJobs: return "stop_accepting_input_and_jobs";
        case CloseStage::FenceLateCallbacks: return "fence_late_callbacks";
        case CloseStage::RequestMediaStop: return "request_media_stop";
        case CloseStage::PersistVerifiedCheckpoint: return "persist_verified_checkpoint";
        case CloseStage::StopDiagnostics: return "stop_diagnostics";
        case CloseStage::WaitOwningThreads: return "wait_owning_threads";
        case CloseStage::StopRendering: return "stop_rendering";
        case CloseStage::ReleaseMediaBinding: return "release_media_binding";
        case CloseStage::ReleaseGlResources: return "release_gl_resources";
        case CloseStage::DestroyEglResources: return "destroy_egl_resources";
        case CloseStage::DestroyWaylandObjects: return "destroy_wayland_objects";
        case CloseStage::FlushDisplay: return "flush_display";
        case CloseStage::DisconnectDisplay: return "disconnect_display";
        case CloseStage::ReleaseHandleState: return "release_handle_state";
        case CloseStage::BreakFrameLoop: return "break_frame_loop";
        case CloseStage::TerminalExit: return "terminal_exit";
    }
    return "idle";
}

PlatformClose::PlatformClose(Clock clock, int64_t timeoutNs)
    : clock_(clock ? std::move(clock) : Clock(steadyNs)),
      timeoutNs_(timeoutNs < 0 ? 0 : timeoutNs) {}

void PlatformClose::setHooks(CloseHooks hooks) {
    std::lock_guard<std::mutex> lock(mutex_);
    hooks_ = std::move(hooks);
}

bool PlatformClose::startCloseLocked(CloseReason reason) {
    if (state_ == CloseState::Closing || state_ == CloseState::Closed ||
        state_ == CloseState::Incomplete)
        return false;
    if (reason == CloseReason::None) return false;
    state_ = CloseState::Closing;
    reason_ = reason;
    stage_ = CloseStage::StopAcceptingInputAndJobs;
    startedNs_ = clock_();
    deadlineNs_ = startedNs_ + timeoutNs_;
    waitStopRequested_ = false;
    diagnosticsStopRequested_ = false;
    breakCalled_ = false;
    outcomeRecorded_ = false;
    return true;
}

bool PlatformClose::requestHomeExit() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (state_ != CloseState::Running) return false; // duplicate/closed coalesce
    state_ = CloseState::AwaitingConfirmation;
    stage_ = CloseStage::Idle;
    return true;
}

bool PlatformClose::confirmHomeExit() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (state_ != CloseState::AwaitingConfirmation) return false;
    return startCloseLocked(CloseReason::HomeExit);
}

bool PlatformClose::cancelHomeExit() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (state_ != CloseState::AwaitingConfirmation) return false;
    state_ = CloseState::Running;
    stage_ = CloseStage::Idle;
    return true;
}

bool PlatformClose::requestClose(CloseReason reason) {
    std::lock_guard<std::mutex> lock(mutex_);
    return startCloseLocked(reason);
}

CloseState PlatformClose::state() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return state_;
}

CloseReason PlatformClose::reason() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return reason_;
}

CloseStage PlatformClose::stage() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return stage_;
}

bool PlatformClose::awaitingConfirmation() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return state_ == CloseState::AwaitingConfirmation;
}

bool PlatformClose::closeRequested() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return state_ == CloseState::Closing || state_ == CloseState::Closed ||
           state_ == CloseState::Incomplete;
}

bool PlatformClose::incomplete() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return state_ == CloseState::Incomplete;
}

bool PlatformClose::terminalExitRequired() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return state_ == CloseState::Incomplete || outcome_.terminalExitRequired;
}

int PlatformClose::terminalExitCode() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return state_ == CloseState::Closed ? 0 : kIncompleteCleanupExitCode;
}

CloseOutcome PlatformClose::outcome() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return outcome_;
}

void PlatformClose::finishIncomplete(CloseStage missedStage) {
    CloseOutcome result;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (state_ != CloseState::Closing) return;
        state_ = CloseState::Incomplete;
        result.reason = reason_;
        result.state = state_;
        result.incompleteStage = missedStage;
        result.elapsedNs = clock_() - startedNs_;
        result.cleanupComplete = false;
        result.terminalExitRequired = true;
        outcome_ = result;
        outcomeRecorded_ = true;
    }
    // Record before the final loop break so the evidence exists even though the
    // process takes the bounded terminal-exit path afterwards.
    if (hooks_.recordOutcome) hooks_.recordOutcome(result);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stage_ = CloseStage::BreakFrameLoop;
    }
    if (!breakCalled_ && hooks_.breakFrameLoop) {
        breakCalled_ = true;
        hooks_.breakFrameLoop();
    }
    std::lock_guard<std::mutex> lock(mutex_);
    stage_ = CloseStage::TerminalExit;
}

void PlatformClose::advance() {
    for (;;) {
        CloseStage stage;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (state_ != CloseState::Closing) return;
            stage = stage_;
        }
        auto setStage = [this](CloseStage next) {
            std::lock_guard<std::mutex> lock(mutex_);
            stage_ = next;
        };
        switch (stage) {
            case CloseStage::StopAcceptingInputAndJobs:
                setStage(CloseStage::FenceLateCallbacks);
                if (hooks_.stopAcceptingInputAndJobs) hooks_.stopAcceptingInputAndJobs();
                break;
            case CloseStage::FenceLateCallbacks:
                setStage(CloseStage::RequestMediaStop);
                if (hooks_.fenceLateCallbacks) hooks_.fenceLateCallbacks();
                break;
            case CloseStage::RequestMediaStop:
                setStage(CloseStage::PersistVerifiedCheckpoint);
                if (hooks_.requestMediaStop) hooks_.requestMediaStop();
                break;
            case CloseStage::PersistVerifiedCheckpoint:
                setStage(CloseStage::StopDiagnostics);
                if (hooks_.persistVerifiedCheckpoint) hooks_.persistVerifiedCheckpoint();
                break;
            case CloseStage::StopDiagnostics: {
                if (!diagnosticsStopRequested_) {
                    diagnosticsStopRequested_ = true;
                    if (hooks_.requestDiagnosticsStop) hooks_.requestDiagnosticsStop();
                }
                const bool settled = hooks_.diagnosticsSettled
                                         ? hooks_.diagnosticsSettled()
                                         : true;
                if (!settled) {
                    int64_t now = 0;
                    int64_t deadline = 0;
                    {
                        std::lock_guard<std::mutex> lock(mutex_);
                        now = clock_();
                        deadline = deadlineNs_;
                    }
                    if (now >= deadline) finishIncomplete(CloseStage::StopDiagnostics);
                    return;
                }
                setStage(CloseStage::WaitOwningThreads);
                break;
            }
            case CloseStage::WaitOwningThreads: {
                if (!waitStopRequested_) {
                    waitStopRequested_ = true;
                    if (hooks_.requestOwningThreadsStop) hooks_.requestOwningThreadsStop();
                }
                const bool settled = hooks_.owningThreadsSettled
                                         ? hooks_.owningThreadsSettled()
                                         : true;
                if (!settled) {
                    int64_t now = 0;
                    int64_t deadline = 0;
                    {
                        std::lock_guard<std::mutex> lock(mutex_);
                        now = clock_();
                        deadline = deadlineNs_;
                    }
                    // A worker that settles exactly at the deadline is adopted
                    // first; only a still-running owner at/after the deadline
                    // takes the bounded terminal-exit path.
                    if (now >= deadline) finishIncomplete(CloseStage::WaitOwningThreads);
                    return;
                }
                setStage(CloseStage::StopRendering);
                break;
            }
            case CloseStage::StopRendering:
                setStage(CloseStage::ReleaseMediaBinding);
                if (hooks_.stopRendering) hooks_.stopRendering();
                break;
            case CloseStage::ReleaseMediaBinding:
                setStage(CloseStage::ReleaseGlResources);
                if (hooks_.releaseMediaBinding) hooks_.releaseMediaBinding();
                break;
            case CloseStage::ReleaseGlResources:
                setStage(CloseStage::DestroyEglResources);
                if (hooks_.releaseGlResources) hooks_.releaseGlResources();
                break;
            case CloseStage::DestroyEglResources:
                setStage(CloseStage::DestroyWaylandObjects);
                if (hooks_.destroyEglResources) hooks_.destroyEglResources();
                break;
            case CloseStage::DestroyWaylandObjects:
                setStage(CloseStage::FlushDisplay);
                if (hooks_.destroyWaylandObjects) hooks_.destroyWaylandObjects();
                break;
            case CloseStage::FlushDisplay:
                setStage(CloseStage::DisconnectDisplay);
                if (hooks_.flushDisplay) hooks_.flushDisplay();
                break;
            case CloseStage::DisconnectDisplay:
                setStage(CloseStage::ReleaseHandleState);
                if (hooks_.disconnectDisplay) hooks_.disconnectDisplay();
                break;
            case CloseStage::ReleaseHandleState:
                setStage(CloseStage::BreakFrameLoop);
                if (hooks_.releaseHandleState) hooks_.releaseHandleState();
                break;
            case CloseStage::BreakFrameLoop: {
                CloseOutcome result;
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    state_ = CloseState::Closed;
                    result.reason = reason_;
                    result.state = state_;
                    result.incompleteStage = CloseStage::Idle;
                    result.elapsedNs = clock_() - startedNs_;
                    result.cleanupComplete = true;
                    result.terminalExitRequired = false;
                    outcome_ = result;
                    outcomeRecorded_ = true;
                }
                // Record before the final loop break: breaking the frame loop is
                // the LAST step of close, never the close path itself.
                if (hooks_.recordOutcome) hooks_.recordOutcome(result);
                if (!breakCalled_ && hooks_.breakFrameLoop) {
                    breakCalled_ = true;
                    hooks_.breakFrameLoop();
                }
                return;
            }
            default:
                return;
        }
    }
}

} // namespace platform
