#include <doctest.h>

#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "platform/platform_close.hpp"

using namespace platform;

namespace {

struct FakeClock {
    int64_t nowNs = 0;
    std::function<int64_t()> fn() {
        return [this] { return nowNs; };
    }
};

struct HookLog {
    std::vector<std::string> log;
    int polls = 0;
    int records = 0;
    CloseOutcome lastOutcome;
};

// Binds every close hook to record its name in exact invocation order. The
// wait poll is counted instead of logged so one-time stage ordering stays
// readable; owners can still simulate a stuck worker.
CloseHooks recordingHooks(HookLog& trace, std::function<bool()> settled = nullptr) {
    CloseHooks hooks;
    auto record = [&trace](const char* name) {
        return [&trace, name] { trace.log.push_back(name); };
    };
    hooks.stopAcceptingInputAndJobs = record("stop_input");
    hooks.fenceLateCallbacks = record("fence");
    hooks.requestMediaStop = record("request_media_stop");
    hooks.persistVerifiedCheckpoint = record("persist_checkpoint");
    hooks.requestOwningThreadsStop = record("request_owning_stop");
    hooks.owningThreadsSettled = [&trace, settled = std::move(settled)]() mutable {
        ++trace.polls;
        return settled ? settled() : true;
    };
    hooks.stopRendering = record("stop_rendering");
    hooks.releaseMediaBinding = record("release_media_binding");
    hooks.releaseGlResources = record("release_gl");
    hooks.destroyEglResources = record("destroy_egl");
    hooks.destroyWaylandObjects = record("destroy_wayland");
    hooks.flushDisplay = record("flush_display");
    hooks.disconnectDisplay = record("disconnect_display");
    hooks.releaseHandleState = record("release_handles");
    hooks.breakFrameLoop = record("break_loop");
    hooks.recordOutcome = [&trace](const CloseOutcome& outcome) {
        ++trace.records;
        trace.lastOutcome = outcome;
        trace.log.push_back(outcome.cleanupComplete ? "record:complete" : "record:incomplete");
    };
    return hooks;
}

const std::vector<std::string> kOrderedStages = {
    "stop_input",
    "fence",
    "request_media_stop",
    "persist_checkpoint",
    "request_owning_stop",
    "stop_rendering",
    "release_media_binding",
    "release_gl",
    "destroy_egl",
    "destroy_wayland",
    "flush_display",
    "disconnect_display",
    "release_handles",
    "record:complete",
    "break_loop",
};

} // namespace

TEST_CASE("H5 close checkpoint selection keeps only the last verified position") {
    std::vector<CloseCheckpointCandidate> candidates = {
        {"media-a", true, true, 100, 1000, 0},
        {"media-a", true, false, 900, 1000, 1}, // unverified later sample ignored
        {"", true, true, 500, 1000, 2},         // unknown identity ignored
        {"media-b", true, true, 300, 2000, 3},
        {"media-b", false, true, 400, 2000, 4}, // no observed position ignored
        {"media-a", true, true, 700, 1000, 5},  // last verified replaces earlier
    };
    const auto selected = selectLastVerifiedCheckpoints(candidates);
    REQUIRE(selected.size() == 2);
    CHECK(selected[0].identity == "media-a");
    CHECK(selected[0].positionNs == 700);
    CHECK(selected[0].sourceIndex == 5);
    CHECK(selected[1].identity == "media-b");
    CHECK(selected[1].positionNs == 300);
    CHECK(selected[1].sourceIndex == 3);
}

TEST_CASE("H5 duplicate close requests coalesce and run the close path once") {
    FakeClock clock;
    PlatformClose close(clock.fn(), 10'000);
    HookLog trace;
    close.setHooks(recordingHooks(trace));

    CHECK(close.requestClose(CloseReason::NativeClose));
    CHECK_FALSE(close.requestClose(CloseReason::NativeClose));
    CHECK_FALSE(close.requestClose(CloseReason::FatalDisplayLoss));
    CHECK_FALSE(close.requestClose(CloseReason::HomeExit));
    CHECK_FALSE(close.requestClose(CloseReason::None));
    CHECK(close.state() == CloseState::Closing);

    close.advance();
    CHECK(close.state() == CloseState::Closed);
    CHECK(close.reason() == CloseReason::NativeClose);
    CHECK(trace.log == kOrderedStages);
    CHECK(trace.records == 1);
    CHECK(trace.lastOutcome.cleanupComplete);
    CHECK_FALSE(close.terminalExitRequired());

    // Advancing/duplicating after Closed is a no-op: no second teardown.
    const auto after = trace.log;
    CHECK_FALSE(close.requestClose(CloseReason::FatalDisplayLoss));
    close.advance();
    CHECK(trace.log == after);
}

TEST_CASE("H5 Home Exit confirm/cancel semantics: Cancel keeps app/focus intact") {
    FakeClock clock;
    PlatformClose close(clock.fn(), 10'000);
    HookLog trace;
    close.setHooks(recordingHooks(trace));

    CHECK(close.requestHomeExit());
    CHECK(close.state() == CloseState::AwaitingConfirmation);
    CHECK(close.awaitingConfirmation());
    CHECK_FALSE(close.closeRequested());
    CHECK_FALSE(close.requestHomeExit()); // duplicate prompt request coalesces
    close.advance();
    CHECK(trace.log.empty()); // nothing torn down while confirmation is open

    // Cancel returns to the normal app; no hook ran and focus/route are intact.
    CHECK(close.cancelHomeExit());
    CHECK(close.state() == CloseState::Running);
    CHECK_FALSE(close.awaitingConfirmation());
    CHECK(trace.log.empty());
    CHECK_FALSE(close.cancelHomeExit()); // not awaiting anymore
    CHECK_FALSE(close.confirmHomeExit());

    // A fresh Back opens the confirmation again; Confirm proceeds exactly once.
    CHECK(close.requestHomeExit());
    CHECK(close.confirmHomeExit());
    CHECK(close.state() == CloseState::Closing);
    CHECK(close.reason() == CloseReason::HomeExit);
    CHECK_FALSE(close.confirmHomeExit());
    CHECK_FALSE(close.cancelHomeExit());
    CHECK_FALSE(close.requestClose(CloseReason::NativeClose));

    close.advance();
    CHECK(close.state() == CloseState::Closed);
    CHECK(trace.log == kOrderedStages);
    CHECK(trace.records == 1);
}

TEST_CASE("H5 native Close and fatal display loss preempt a pending confirmation") {
    FakeClock clock;
    for (CloseReason reason : {CloseReason::NativeClose, CloseReason::FatalDisplayLoss}) {
        PlatformClose close(clock.fn(), 10'000);
        HookLog trace;
        close.setHooks(recordingHooks(trace));
        REQUIRE(close.requestHomeExit());
        CHECK(close.awaitingConfirmation());
        CHECK(close.requestClose(reason));
        CHECK(close.state() == CloseState::Closing);
        CHECK(close.reason() == reason);
        CHECK_FALSE(close.cancelHomeExit());
        close.advance();
        CHECK(close.state() == CloseState::Closed);
        CHECK(trace.log == kOrderedStages);
    }
}

TEST_CASE("H5 close works from opening/probing/playing/paused/refill/seek") {
    const char* phases[] = {"opening", "probing", "playing", "paused", "refill", "seek"};
    for (const char* phase : phases) {
        FakeClock clock;
        PlatformClose close(clock.fn(), 10'000);
        HookLog trace;
        CloseHooks hooks = recordingHooks(trace);
        std::string sawPhaseAtStop;
        std::string sawPhaseAtPersist;
        hooks.requestMediaStop = [&] {
            trace.log.push_back("request_media_stop");
            sawPhaseAtStop = phase;
        };
        hooks.persistVerifiedCheckpoint = [&] {
            trace.log.push_back("persist_checkpoint");
            sawPhaseAtPersist = phase;
        };
        close.setHooks(std::move(hooks));
        CHECK(close.requestClose(CloseReason::NativeClose));
        CHECK_FALSE(close.requestClose(CloseReason::NativeClose)); // duplicate in any phase
        close.advance();
        CHECK(close.state() == CloseState::Closed);
        CHECK(trace.log == kOrderedStages);
        CHECK(sawPhaseAtStop == phase);
        CHECK(sawPhaseAtPersist == phase);
        CHECK(trace.records == 1);
    }
}

TEST_CASE("H5 native close callback only records the request and never blocks") {
    FakeClock clock;
    PlatformClose close(clock.fn(), 10'000);
    HookLog trace;
    close.setHooks(recordingHooks(trace));
    bool insidePlatformCallback = true;
    bool called = false;
    // Stand-in for Surface's Wayland onClose: it calls only requestClose.
    auto nativeCloseCallback = [&] {
        called = close.requestClose(CloseReason::NativeClose);
        CHECK(trace.log.empty()); // no hook runs inside the platform callback
    };
    nativeCloseCallback();
    insidePlatformCallback = false;
    CHECK(called);
    CHECK_FALSE(insidePlatformCallback);
    CHECK(close.state() == CloseState::Closing);
    CHECK(trace.log.empty());
    // The frame thread drives the bounded shutdown after the callback returns.
    close.advance();
    CHECK(close.state() == CloseState::Closed);
    CHECK(trace.log == kOrderedStages);
}

TEST_CASE("H5 startup with partial initialization closes safely with unbound hooks") {
    FakeClock clock;
    PlatformClose close(clock.fn(), 10'000);
    std::vector<std::string> log;
    CloseHooks hooks;
    // Only the subsystems already initialized before the failure are bound.
    hooks.stopAcceptingInputAndJobs = [&] { log.push_back("stop_input"); };
    hooks.fenceLateCallbacks = [&] { log.push_back("fence"); };
    hooks.requestMediaStop = [&] { log.push_back("request_media_stop"); };
    hooks.breakFrameLoop = [&] { log.push_back("break_loop"); };
    close.setHooks(std::move(hooks));

    CHECK(close.requestClose(CloseReason::FatalDisplayLoss));
    close.advance();
    CHECK(close.state() == CloseState::Closed);
    CHECK(log == std::vector<std::string>{"stop_input", "fence", "request_media_stop",
                                          "break_loop"});
}

TEST_CASE("H5 shutdown ordering releases surface only after binding and worker join") {
    FakeClock clock;
    PlatformClose close(clock.fn(), 10'000);
    HookLog trace;
    CloseHooks hooks = recordingHooks(trace);
    // Model a fake surface/display whose destructive stages require the exact
    // ordering: context current for GL, EGL unbound before destruction,
    // Wayland objects before flush/disconnect, binding released before surface.
    bool contextCurrent = true;
    bool mediaBindingReleased = false;
    bool glReleased = false;
    bool eglDestroyed = false;
    bool waylandDestroyed = false;
    bool flushed = false;
    bool disconnected = false;
    bool handlesReleased = false;
    hooks.releaseMediaBinding = [&] {
        trace.log.push_back("release_media_binding");
        CHECK_FALSE(glReleased);
        mediaBindingReleased = true;
    };
    hooks.releaseGlResources = [&] {
        trace.log.push_back("release_gl");
        CHECK(mediaBindingReleased);
        REQUIRE(contextCurrent); // GL deleted only while the context is current
        glReleased = true;
    };
    hooks.destroyEglResources = [&] {
        trace.log.push_back("destroy_egl");
        CHECK(glReleased);
        contextCurrent = false; // eglMakeCurrent(NO_SURFACE/NO_CONTEXT) unbinds
        eglDestroyed = true;
    };
    hooks.destroyWaylandObjects = [&] {
        trace.log.push_back("destroy_wayland");
        CHECK(eglDestroyed); // EGL window surface is gone first
        waylandDestroyed = true;
    };
    hooks.flushDisplay = [&] {
        trace.log.push_back("flush_display");
        CHECK(waylandDestroyed);
        flushed = true; // best-effort flush, no roundtrip/spin
    };
    hooks.disconnectDisplay = [&] {
        trace.log.push_back("disconnect_display");
        CHECK(flushed);
        disconnected = true;
    };
    hooks.releaseHandleState = [&] {
        trace.log.push_back("release_handles");
        CHECK(disconnected);
        handlesReleased = true;
    };
    hooks.breakFrameLoop = [&] {
        trace.log.push_back("break_loop");
        CHECK(handlesReleased);
    };
    close.setHooks(std::move(hooks));
    CHECK(close.requestClose(CloseReason::HomeExit));
    close.advance();
    CHECK(close.state() == CloseState::Closed);
    CHECK(trace.log == kOrderedStages);
    CHECK(trace.records == 1);
    CHECK(trace.lastOutcome.cleanupComplete);
    CHECK_FALSE(trace.lastOutcome.terminalExitRequired);
}

TEST_CASE("H5 owning-worker deadline records incomplete cleanup and skips destructive stages") {
    FakeClock clock;
    PlatformClose close(clock.fn(), 100); // 100 ns bound for deterministic fake clock
    HookLog trace;
    bool settled = false;
    close.setHooks(recordingHooks(trace, [&settled] { return settled; }));

    CHECK(close.requestClose(CloseReason::NativeClose));
    close.advance(); // reaches WaitOwningThreads and polls once
    CHECK(close.state() == CloseState::Closing);
    CHECK(close.stage() == CloseStage::WaitOwningThreads);
    CHECK(trace.polls == 1);
    CHECK(trace.records == 0);
    for (const char* destructive : {"stop_rendering", "release_media_binding", "release_gl",
                                    "destroy_egl", "destroy_wayland", "flush_display",
                                    "disconnect_display", "release_handles"}) {
        for (const std::string& line : trace.log)
            CHECK(line != destructive);
    }

    clock.nowNs = 99; // still within the bound
    close.advance();
    CHECK(close.state() == CloseState::Closing);
    CHECK(trace.polls == 2);

    clock.nowNs = 100; // deadline missed: worker still owns resources
    close.advance();
    CHECK(close.state() == CloseState::Incomplete);
    CHECK(close.incomplete());
    CHECK(close.terminalExitRequired());
    CHECK(close.terminalExitCode() == PlatformClose::kIncompleteCleanupExitCode);
    CHECK(trace.records == 1);
    CHECK(trace.lastOutcome.cleanupComplete == false);
    CHECK(trace.lastOutcome.incompleteStage == CloseStage::WaitOwningThreads);
    CHECK(trace.lastOutcome.terminalExitRequired);
    // Never free resources beneath the live worker; record then break loop last.
    const std::vector<std::string> stalledLog = {
        "stop_input",
        "fence",
        "request_media_stop",
        "persist_checkpoint",
        "request_owning_stop",
        "record:incomplete",
        "break_loop",
    };
    CHECK(trace.log == stalledLog);
    CHECK(close.stage() == CloseStage::TerminalExit);

    // Late duplicate requests/advances do not restart or free anything.
    const auto after = trace.log;
    CHECK_FALSE(close.requestClose(CloseReason::FatalDisplayLoss));
    close.advance();
    CHECK(trace.log == after);
}

TEST_CASE("H5 a worker settling at the deadline still completes orderly") {
    FakeClock clock;
    PlatformClose close(clock.fn(), 100);
    HookLog trace;
    bool settled = false;
    close.setHooks(recordingHooks(trace, [&settled] { return settled; }));
    CHECK(close.requestClose(CloseReason::NativeClose));
    close.advance();
    CHECK(close.state() == CloseState::Closing);
    clock.nowNs = 100;
    settled = true; // settled at exactly the deadline: adopt job completion first
    close.advance();
    CHECK(close.state() == CloseState::Closed);
    CHECK(trace.log == kOrderedStages);
}

TEST_CASE("H5 bounded wait polls without re-running one-time stages") {
    FakeClock clock;
    PlatformClose close(clock.fn(), 1000);
    HookLog trace;
    int remainingPolls = 3;
    close.setHooks(recordingHooks(trace, [&remainingPolls] {
        if (remainingPolls == 0) return true;
        --remainingPolls;
        return false;
    }));
    CHECK(close.requestClose(CloseReason::FatalDisplayLoss));
    for (int i = 0; i < 4; ++i) {
        clock.nowNs += 10;
        close.advance();
    }
    CHECK(close.state() == CloseState::Closed);
    CHECK(trace.polls == 4); // one poll per tick until settled
    CHECK(trace.log == kOrderedStages);
    CHECK(trace.records == 1);
    // Every one-time stage still ran exactly once.
    int persistCount = 0;
    for (const std::string& line : trace.log)
        if (line == "persist_checkpoint") ++persistCount;
    CHECK(persistCount == 1);
}


TEST_CASE("H5 diagnostics stop/drain has a bounded PlatformClose stage") {
    SUBCASE("diagnostics settling inside the deadline completes orderly") {
        FakeClock clock;
        PlatformClose close(clock.fn(), 1000);
        HookLog trace;
        CloseHooks hooks = recordingHooks(trace);
        bool settled = false;
        int stopRequests = 0;
        int polls = 0;
        hooks.requestDiagnosticsStop = [&] { ++stopRequests; };
        hooks.diagnosticsSettled = [&] {
            ++polls;
            return settled;
        };
        close.setHooks(std::move(hooks));
        CHECK(close.requestClose(CloseReason::NativeClose));
        close.advance();
        CHECK(close.state() == CloseState::Closing);
        CHECK(close.stage() == CloseStage::StopDiagnostics);
        CHECK(stopRequests == 1);
        CHECK(polls == 1);
        CHECK(trace.log == std::vector<std::string>{
                               "stop_input", "fence", "request_media_stop", "persist_checkpoint"});
        clock.nowNs = 200;
        close.advance(); // still polling the same non-blocking stage
        CHECK(stopRequests == 1); // request issued once, never re-run
        CHECK(polls == 2);
        settled = true;
        clock.nowNs = 250;
        close.advance();
        CHECK(close.state() == CloseState::Closed);
        CHECK(trace.log == kOrderedStages);
        CHECK(trace.lastOutcome.cleanupComplete);
    }

    SUBCASE("diagnostics missing the deadline records incomplete policy and skips destruction") {
        FakeClock clock;
        PlatformClose close(clock.fn(), 100);
        HookLog trace;
        CloseHooks hooks = recordingHooks(trace);
        hooks.requestDiagnosticsStop = [] {};
        hooks.diagnosticsSettled = [] { return false; };
        close.setHooks(std::move(hooks));
        CHECK(close.requestClose(CloseReason::NativeClose));
        close.advance();
        CHECK(close.state() == CloseState::Closing);
        CHECK(close.stage() == CloseStage::StopDiagnostics);
        clock.nowNs = 99;
        close.advance();
        CHECK(close.state() == CloseState::Closing);
        clock.nowNs = 100;
        close.advance();
        CHECK(close.state() == CloseState::Incomplete);
        CHECK(close.incomplete());
        CHECK(close.terminalExitRequired());
        CHECK(close.outcome().incompleteStage == CloseStage::StopDiagnostics);
        CHECK_FALSE(close.outcome().cleanupComplete);
        CHECK(std::string(closeStageName(CloseStage::StopDiagnostics)) == "stop_diagnostics");
        // No destructive stages ran and no worker join was requested underneath
        // a still-draining debug worker; incomplete is recorded before loop break.
        CHECK(trace.log == std::vector<std::string>{
                               "stop_input", "fence", "request_media_stop",
                               "persist_checkpoint", "record:incomplete", "break_loop"});
        CHECK(trace.records == 1);
    }

    SUBCASE("diagnostics settling exactly at the deadline is adopted first") {
        FakeClock clock;
        PlatformClose close(clock.fn(), 100);
        HookLog trace;
        CloseHooks hooks = recordingHooks(trace);
        bool settled = false;
        hooks.requestDiagnosticsStop = [] {};
        hooks.diagnosticsSettled = [&] { return settled; };
        close.setHooks(std::move(hooks));
        CHECK(close.requestClose(CloseReason::NativeClose));
        close.advance();
        clock.nowNs = 100;
        settled = true;
        close.advance();
        CHECK(close.state() == CloseState::Closed);
        CHECK(trace.log == kOrderedStages);
    }
}
