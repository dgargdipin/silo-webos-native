#include <doctest.h>

#include <mutex>
#include <string>

#include "player/pipeline_adapter.hpp"

// Adapter contract (Astra packet A): the Feed response rule and the teardown
// state machine the device file relies on. They live in the header because the
// Starfish adapter itself is TARGET_WEBOS-only, so this is the only place the
// host suite can observe them.
namespace {

using player::FeedResult;
using player::UnloadLifecycle;

FeedResult reply(const std::string& response) { return player::classifyFeedResponse(response); }

// The adapter state machine's own state, outside the TARGET_WEBOS adapter.
struct DispatchFixture {
    std::mutex mutex;
    player::PipelineStats stats;
    player::EosTracker eos;
    player::SeekSetup seek;
    player::CallbackGap frameGap;
    uint64_t eventSeq = 0;
    bool playOk = false;
    bool playFailed = false;
    std::string pendingHdr;
    player::CallbackDispatch dispatch;

    DispatchFixture()
        : dispatch(player::CallbackDispatch::State{mutex, stats, eos, seek, frameGap, eventSeq,
                                                   playOk, playFailed, pendingHdr}) {}
    // One Load registration: the callback context the firmware delivers for it.
    void registerLoad(uint64_t context) {
        eos.setCallbackContext(context);
        eos.reset(context);
    }
    player::CallbackDispatch::Actions loadCompleted(uint64_t context) {
        return dispatch.onEvent(context, player::CallbackEvent::LoadCompleted, 0, "LOADCOMPLETED",
                                0, "", 1000);
    }
};

} // namespace

TEST_CASE("adapter contract: exact Feed accept responses") {
    CHECK(reply("Ok") == FeedResult::Ok);
    CHECK(reply("BufferFull") == FeedResult::BufferFull);
    // Firmware padding is not a different status (a trailing NUL or newline
    // from the C ABI must not turn an accepted packet into a failure).
    CHECK(reply("Ok\n") == FeedResult::Ok);
    CHECK(reply("Ok\r\n") == FeedResult::Ok);
    CHECK(reply(" BufferFull ") == FeedResult::BufferFull);
}

TEST_CASE("adapter contract: unknown Feed responses are an error, never success") {
    // The previous substring match accepted every one of these.
    CHECK(reply("NotOk") == FeedResult::Error);
    CHECK(reply("OkHttp") == FeedResult::Error);
    CHECK(reply("BufferFullOk") == FeedResult::Error);
    CHECK(reply("Ok BufferFull") == FeedResult::Error);
    CHECK(reply("xOk") == FeedResult::Error);
    // Case and encoding differences are unknown, not accepted.
    CHECK(reply("OK") == FeedResult::Error);
    CHECK(reply("ok") == FeedResult::Error);
    // Empty and whitespace-only replies are unknown.
    CHECK(reply("") == FeedResult::Error);
    CHECK(reply(" \t\r\n") == FeedResult::Error);
    // A firmware error text is an error even when it contains a status word.
    CHECK(reply("Error: BufferFull overflow") == FeedResult::Error);
}

TEST_CASE("adapter contract: one Unload per load, repeats are idempotent") {
    UnloadLifecycle teardown;
    teardown.onLoad();
    CHECK(teardown.begin() == UnloadLifecycle::Action::InvokeAbi);
    teardown.onAwaitingCompletion();
    CHECK_FALSE(teardown.complete());
    teardown.onCompletionObserved();
    CHECK(teardown.complete());
    // Repeated stop: success without a second ABI call.
    CHECK(teardown.begin() == UnloadLifecycle::Action::AlreadyComplete);
    CHECK(teardown.begin() == UnloadLifecycle::Action::AlreadyComplete);
}

TEST_CASE("adapter contract: destructor after an explicit unload does not unload again") {
    UnloadLifecycle teardown;
    teardown.onLoad();
    // Explicit unload: the completion arrives from inside the ABI call.
    CHECK(teardown.begin() == UnloadLifecycle::Action::InvokeAbi);
    teardown.onCompletionObserved();
    // Destructor: it asks the same question and must not reach the ABI.
    CHECK(teardown.begin() == UnloadLifecycle::Action::AlreadyComplete);
    CHECK(teardown.complete());
}

TEST_CASE("adapter contract: a new load re-arms exactly one Unload") {
    UnloadLifecycle teardown;
    teardown.onLoad();
    CHECK(teardown.begin() == UnloadLifecycle::Action::InvokeAbi);
    teardown.onAwaitingCompletion();
    teardown.onCompletionObserved();
    // Second playback run on the same adapter.
    teardown.onLoad();
    CHECK_FALSE(teardown.complete());
    CHECK(teardown.begin() == UnloadLifecycle::Action::InvokeAbi);
    teardown.onAwaitingCompletion();
    teardown.onCompletionObserved();
    CHECK(teardown.begin() == UnloadLifecycle::Action::AlreadyComplete);
}

TEST_CASE("adapter contract: an unproven Unload is never reported as success") {
    UnloadLifecycle teardown;
    teardown.onLoad();
    CHECK(teardown.begin() == UnloadLifecycle::Action::InvokeAbi);
    teardown.onAbiRefused(); // Unload() returned false / threw
    CHECK_FALSE(teardown.complete());
    // A repeat must not re-invoke the ABI and must not claim a teardown.
    CHECK(teardown.begin() == UnloadLifecycle::Action::Pending);
}

TEST_CASE("adapter contract: an in-flight or timed-out Unload reports pending") {
    UnloadLifecycle teardown;
    teardown.onLoad();
    CHECK(teardown.begin() == UnloadLifecycle::Action::InvokeAbi);
    // UNLOADCOMPLETED never arrived within the caller's bound.
    teardown.onAwaitingCompletion();
    CHECK(teardown.begin() == UnloadLifecycle::Action::Pending); // still in flight
    teardown.onTimeout();
    CHECK_FALSE(teardown.complete());
    CHECK(teardown.begin() == UnloadLifecycle::Action::Pending); // unproven, not success
}

TEST_CASE("adapter contract: a late UNLOADCOMPLETED still proves the teardown") {
    UnloadLifecycle teardown;
    teardown.onLoad();
    CHECK(teardown.begin() == UnloadLifecycle::Action::InvokeAbi);
    teardown.onAwaitingCompletion();
    teardown.onTimeout();
    // The firmware delivered the completion after the timeout: positive
    // evidence outranks the timeout, and no further unload is attempted.
    teardown.onCompletionObserved();
    CHECK(teardown.complete());
    CHECK(teardown.begin() == UnloadLifecycle::Action::AlreadyComplete);
}

TEST_CASE("adapter contract: Play is reserved exactly once per load generation") {
    DispatchFixture f;
    f.registerLoad(1);
    const auto first = f.loadCompleted(1);
    CHECK(first.wantPlay);
    CHECK(f.stats.playRequests == 1);
    CHECK(f.stats.playDuplicates == 0);

    // A second LOADCOMPLETED arrives before the first Play committed: the
    // generation already reserved its Play, so this one is ignored and counted.
    const auto duplicate = f.loadCompleted(1);
    CHECK_FALSE(duplicate.wantPlay);
    CHECK(f.stats.playRequests == 1);
    CHECK(f.stats.playDuplicates == 1);
    CHECK(f.stats.loadCompleted == 2); // the callback itself is still evidence

    CHECK(f.dispatch.admitPlay(1));
    CHECK(f.dispatch.commitPlay(1, true));
    CHECK(f.stats.playAccepted);

    // A late duplicate still does not reserve another Play.
    const auto late = f.loadCompleted(1);
    CHECK_FALSE(late.wantPlay);
    CHECK(f.stats.playRequests == 1);
    CHECK(f.stats.playDuplicates == 2);
}

TEST_CASE("adapter contract: Play is admitted only after HDR signalling is accepted") {
    DispatchFixture f;
    f.registerLoad(1);
    f.pendingHdr = "hdr-payload";
    f.stats.hdrState = player::HdrSignalling::Pending; // stored by setHdrInfo()
    const auto actions = f.loadCompleted(1);
    REQUIRE(actions.wantHdr == "hdr-payload");
    CHECK(actions.wantPlay); // requested, but admission is decided after the HDR call
    // The payload was only stored: Play must not start an unsignalled picture.
    CHECK_FALSE(f.dispatch.admitPlay(1));

    // The firmware refuses the deferred call: the state says Failed and Play
    // stays refused, so nothing is fed or played for this attempt.
    CHECK(f.dispatch.commitHdr(1, actions.wantHdr, true, false));
    CHECK(f.stats.hdrState == player::HdrSignalling::Failed);
    CHECK_FALSE(f.dispatch.admitPlay(1));

    // Accepted: Play is admitted.
    CHECK(f.dispatch.commitHdr(1, "hdr-payload", true, true));
    CHECK(f.stats.hdrState == player::HdrSignalling::Accepted);
    CHECK(f.dispatch.admitPlay(1));

    // A route with no HDR declaration was never blocked.
    DispatchFixture plain;
    plain.registerLoad(1);
    CHECK(plain.loadCompleted(1).wantPlay);
    CHECK(plain.dispatch.admitPlay(1));
}

TEST_CASE("adapter contract: a setup needs decode-time and segment success to start") {
    using player::SetupOutcome;
    CHECK(player::classifySetup(true, true, false) == SetupOutcome::Applied);
    // An accepted segment event does not make a startup whose decode-time
    // setup failed a started segment.
    CHECK(player::classifySetup(false, true, false) == SetupOutcome::Failed);
    CHECK(player::classifySetup(false, false, false) == SetupOutcome::Failed);
    CHECK(player::classifySetup(true, false, false) == SetupOutcome::Failed);
    // A null pipeline (getPipeline() null) defers the retry, so the packet is
    // retained rather than refused.
    CHECK(player::classifySetup(true, false, true) == SetupOutcome::Deferred);
    CHECK(player::classifySetup(false, false, true) == SetupOutcome::Deferred);

    // Feed admission: only an applied setup lets the packet through.
    CHECK(player::feedAdmission(SetupOutcome::Applied) == FeedResult::Ok);
    CHECK(player::feedAdmission(SetupOutcome::Deferred) == FeedResult::BufferFull);
    CHECK(player::feedAdmission(SetupOutcome::Failed) == FeedResult::Error);
}
