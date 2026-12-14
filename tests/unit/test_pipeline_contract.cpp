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

TEST_CASE("adapter contract: the measured JSON Feed reply is classified") {
    // Measured on the TV: the firmware answers with a small JSON object. A
    // strict bare-token classifier refused it and the session reported
    // "pipeline refused a packet" with zero packets accepted.
    CHECK(player::classifyFeedResponse(R"({"returnValue":"Ok"})") == player::FeedResult::Ok);
    CHECK(player::classifyFeedResponse(R"({"returnValue":"BufferFull"})") ==
          player::FeedResult::BufferFull);
    CHECK(player::classifyFeedResponse(" \n{\"returnValue\":\"Ok\"}\r\n ") ==
          player::FeedResult::Ok);
    // Unknown values, other keys and malformed documents stay errors.
    CHECK(player::classifyFeedResponse(R"({"returnValue":"NotOk"})") == player::FeedResult::Error);
    CHECK(player::classifyFeedResponse(R"({"returnValue":""})") == player::FeedResult::Error);
    CHECK(player::classifyFeedResponse(R"({"other":"Ok"})") == player::FeedResult::Error);
    CHECK(player::classifyFeedResponse(R"({"returnValue":)") == player::FeedResult::Error);
    // A real parser, not a substring search (the periodic review reproduced
    // these three as accepted by the old hand-rolled scan).
    CHECK(player::classifyFeedResponse(R"({"a":{"returnValue":"Ok"}})") ==
          player::FeedResult::Error);
    CHECK(player::classifyFeedResponse(R"({"returnValue":"NotOk","returnValue":"Ok"})") ==
          player::FeedResult::Error);
    CHECK(player::classifyFeedResponse(R"({"returnValue":"Ok","extra":1})") ==
          player::FeedResult::Error);
    CHECK(player::classifyFeedResponse(R"({"returnValue":"Ok"junk})") ==
          player::FeedResult::Error);
    // An escaped key beside a duplicate plain one parses to a success while a
    // raw scan sees a single member: decoded members decide, and duplicates are
    // refused (review P0.4).
    CHECK(player::classifyFeedResponse(R"({"return\u0056alue":"Error","returnValue":"Ok"})") ==
          player::FeedResult::Error);
    CHECK(player::classifyFeedResponse(R"({"returnValue":"Ok","return\u0056alue":"Error"})") ==
          player::FeedResult::Error);
    CHECK(player::classifyFeedResponse("{\"returnValue\":\"Ok\"") == player::FeedResult::Error);
    CHECK(player::classifyFeedResponse("") == player::FeedResult::Error);
}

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

TEST_CASE("adapter contract: a stale Load registration cannot count a PLAYING callback") {
    DispatchFixture f;
    const uint64_t first = 1;
    f.registerLoad(first);
    f.dispatch.onEvent(first, player::CallbackEvent::Playing, 0, "PLAYING", 0, "", 1000);
    CHECK(f.stats.playingObserved);
    CHECK(f.stats.playingCallbacks == 1);

    // A newer Load replaced the registration. A delayed PLAYING from the old
    // one must not advance the counter a resume baselines: it says nothing
    // about the transport that resume reopened.
    const uint64_t second = 2;
    f.registerLoad(second);
    const player::CallbackDispatch::Actions stale =
        f.dispatch.onEvent(first, player::CallbackEvent::Playing, 0, "PLAYING", 0, "", 1001);
    CHECK(stale.stale);
    CHECK(f.stats.staleCallbacks == 1);
    CHECK(f.stats.playingCallbacks == 1);

    f.dispatch.onEvent(second, player::CallbackEvent::Playing, 0, "PLAYING", 0, "", 1002);
    CHECK(f.stats.playingCallbacks == 2);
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

    // A second LOADCOMPLETED arrives before the first Play was dispatched: the
    // generation already reserved its Play, so this one reserves nothing and
    // only reports that a reservation is still pending (the adapter's single
    // admitPlay decides which callback dispatches it).
    const auto duplicate = f.loadCompleted(1);
    CHECK(duplicate.wantPlay);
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

// Astra packet A9 §1: production gated feeding on an observed PLAYING callback,
// which this firmware delivers only once elementary data was submitted. Play
// acceptance authorizes bounded decoder input; the callback is observation.
TEST_CASE("adapter contract: inline_playing_does_not_authorize_unaccepted_play") {
    DispatchFixture f;
    f.registerLoad(1);
    REQUIRE(f.loadCompleted(1).wantPlay);
    // The firmware reports PLAYING from inside Play(), before the call returns.
    (void)f.dispatch.onEvent(1, player::CallbackEvent::Playing, 0, "PLAYING", 0, "", 1000);
    CHECK(f.stats.playingObserved);
    // Observation is not permission: Play has not returned, so nothing is fed.
    CHECK_FALSE(f.stats.playAccepted);
    CHECK_FALSE(f.stats.transportAllowsFeed);
    CHECK_FALSE(f.stats.feedReady);

    REQUIRE(f.dispatch.admitPlay(1));
    f.dispatch.beginPlay(1);
    CHECK(f.stats.playCalls == 1);
    CHECK(f.dispatch.commitPlay(1, true));
    // Play acceptance is what admits data, and the observation stays exactly
    // what it was: a callback.
    CHECK(f.stats.playAccepted);
    CHECK(f.stats.transportAllowsFeed);
    CHECK(f.stats.feedReady);
    CHECK(f.stats.playingObserved);
}

TEST_CASE("adapter contract: duplicate_loadcompleted_dispatches_one_initial_play") {
    DispatchFixture f;
    f.registerLoad(1);
    // The route required HDR signalling and the deferred call found no pipeline:
    // the payload is parked and the declaration stays Pending.
    f.pendingHdr = "hdr-payload";
    f.stats.hdrState = player::HdrSignalling::Pending;
    const auto inlineLoad = f.loadCompleted(1);
    REQUIRE(inlineLoad.wantPlay);
    REQUIRE(inlineLoad.wantHdr == "hdr-payload");
    REQUIRE(f.dispatch.commitHdr(1, inlineLoad.wantHdr, false, false));
    CHECK(f.stats.hdrState == player::HdrSignalling::Pending);
    // The refusal to admit must not consume the generation's only Play.
    CHECK_FALSE(f.dispatch.admitPlay(1));
    CHECK(f.stats.playRequests == 1);
    CHECK(f.stats.initialPlayPending);

    // The firmware re-reports LOADCOMPLETED. No second Play is reserved, and the
    // deferred one is dispatched by this callback instead of being lost.
    const auto duplicate = f.loadCompleted(1);
    CHECK(f.stats.playDuplicates == 1);
    REQUIRE(duplicate.wantPlay);
    REQUIRE(duplicate.wantHdr == "hdr-payload");
    REQUIRE(f.dispatch.commitHdr(1, duplicate.wantHdr, true, true));
    CHECK(f.stats.hdrState == player::HdrSignalling::Accepted);
    REQUIRE(f.dispatch.admitPlay(1));
    CHECK(f.stats.playCalls == 0); // no ABI call before the adapter invokes it
    f.dispatch.beginPlay(1);
    CHECK(f.dispatch.commitPlay(1, true));
    CHECK(f.stats.playRequests == 1);
    CHECK(f.stats.playCalls == 1);
    CHECK(f.stats.playAccepted);

    // Every later duplicate reserves and dispatches nothing further.
    CHECK_FALSE(f.loadCompleted(1).wantPlay);
    CHECK_FALSE(f.dispatch.admitPlay(1));
    CHECK(f.stats.playRequests == 1);
    CHECK(f.stats.playCalls == 1);
}

TEST_CASE("adapter contract: inline_load_cannot_outrun_required_hdr") {
    DispatchFixture f;
    f.registerLoad(1);
    // The route carries its required declaration into the load transaction, and
    // the adapter establishes Pending BEFORE the Load ABI call.
    player::LoadSpec spec;
    spec.hdrInfoJson = "hdr-payload";
    player::declareHdrBeforeLoad(f.stats, f.pendingHdr, spec.hdrInfoJson);
    CHECK(f.stats.hdrState == player::HdrSignalling::Pending);
    CHECK(f.pendingHdr == "hdr-payload");
    CHECK_FALSE(f.stats.feedReady);

    // LOADCOMPLETED arrives inline from inside Load(): the declaration is only
    // Pending, so Play is requested but not admitted.
    const auto inlineLoad = f.loadCompleted(1);
    REQUIRE(inlineLoad.wantPlay);
    REQUIRE(inlineLoad.wantHdr == "hdr-payload");
    CHECK_FALSE(f.dispatch.admitPlay(1));
    CHECK(f.stats.initialPlayPending); // retained, not consumed undispatched

    // The deferred signalling call was accepted: the single Play is admitted.
    REQUIRE(f.dispatch.commitHdr(1, inlineLoad.wantHdr, true, true));
    CHECK(f.stats.hdrState == player::HdrSignalling::Accepted);
    REQUIRE(f.dispatch.admitPlay(1));
    CHECK_FALSE(f.stats.initialPlayPending);
    f.dispatch.beginPlay(1);
    REQUIRE(f.dispatch.commitPlay(1, true));
    CHECK(f.stats.feedReady);

    // A refused declaration is terminal: no Play, no feed, no fallback.
    DispatchFixture refused;
    refused.registerLoad(1);
    player::declareHdrBeforeLoad(refused.stats, refused.pendingHdr, "hdr-payload");
    const auto refusedLoad = refused.loadCompleted(1);
    REQUIRE(refused.dispatch.commitHdr(1, refusedLoad.wantHdr, true, false));
    CHECK(refused.stats.hdrState == player::HdrSignalling::Failed);
    CHECK_FALSE(refused.dispatch.admitPlay(1));
    CHECK_FALSE(refused.stats.feedReady);
}

TEST_CASE("adapter contract: deferred_video_setup_blocks_audio") {
    using player::VideoSetupGate;
    // A Load that declares video arms the barrier: the scheduler may offer audio
    // first, but audio waits for setTimeToDecode -> sendSegmentEvent.
    player::PipelineStats stats;
    stats.videoSetup = VideoSetupGate::Pending;
    CHECK(player::audioFeedAdmission(stats.videoSetup) == FeedResult::BufferFull);
    // Deferred, not refused: the audio head is retained and retried.
    stats.videoSetup = VideoSetupGate::Applied;
    CHECK(player::audioFeedAdmission(stats.videoSetup) == FeedResult::Ok);
    // A refused video setup is terminal for dependent audio too.
    stats.videoSetup = VideoSetupGate::Failed;
    CHECK(player::audioFeedAdmission(stats.videoSetup) == FeedResult::Error);
    // A Load with no video stream has nothing to wait for.
    stats.videoSetup = VideoSetupGate::NotRequired;
    CHECK(player::audioFeedAdmission(stats.videoSetup) == FeedResult::Ok);
}

TEST_CASE("adapter contract: setup decisions are generation-specific") {
    using player::VideoSetupGate;
    player::PipelineStats stats;
    stats.generation = 7;
    player::setVideoSetupGate(stats, VideoSetupGate::Applied);
    CHECK(player::audioFeedAdmission(stats) == FeedResult::Ok);

    // A flush starts generation 8: the Applied decision made for generation 7
    // must not admit dependent audio into a segment whose decode-time and
    // segment setup have not been applied yet.
    stats.generation = 8;
    CHECK(player::audioFeedAdmission(stats) == FeedResult::BufferFull);
    // The flush itself re-arms the barrier for the new generation instead of
    // leaving the previous value available.
    player::rearmVideoSetupGate(stats);
    CHECK(stats.videoSetup == VideoSetupGate::Pending);
    CHECK(stats.videoSetupGeneration == 8);
    CHECK(player::audioFeedAdmission(stats) == FeedResult::BufferFull);

    // The new segment's own applied setup admits audio again, and a refused one
    // refuses it in this generation only.
    player::setVideoSetupGate(stats, VideoSetupGate::Applied);
    CHECK(player::audioFeedAdmission(stats) == FeedResult::Ok);
    stats.generation = 9;
    player::rearmVideoSetupGate(stats);
    player::setVideoSetupGate(stats, VideoSetupGate::Failed);
    CHECK(player::audioFeedAdmission(stats) == FeedResult::Error);

    // A Load that declared no video has nothing to wait for in any generation.
    player::PipelineStats noVideo;
    noVideo.generation = 3;
    player::setVideoSetupGate(noVideo, VideoSetupGate::NotRequired);
    noVideo.generation = 4;
    CHECK(player::audioFeedAdmission(noVideo) == FeedResult::Ok);
}

TEST_CASE("adapter contract: feedReady follows accepted Play, not observation") {
    DispatchFixture f;
    f.registerLoad(1);
    REQUIRE(f.loadCompleted(1).wantPlay);
    // LOADCOMPLETED alone admits no data.
    CHECK_FALSE(f.stats.feedReady);
    REQUIRE(f.dispatch.admitPlay(1));
    REQUIRE(f.dispatch.commitPlay(1, true));
    REQUIRE(f.stats.feedReady);
    // The PLAYING callback adds observation, never permission.
    (void)f.dispatch.onEvent(1, player::CallbackEvent::Playing, 0, "PLAYING", 0, "", 1000);
    CHECK(f.stats.playingObserved);
    CHECK(f.stats.feedReady);

    // A refused Play is terminal: no readiness, no quiet fallback.
    DispatchFixture refused;
    refused.registerLoad(1);
    REQUIRE(refused.loadCompleted(1).wantPlay);
    REQUIRE(refused.dispatch.admitPlay(1));
    REQUIRE(refused.dispatch.commitPlay(1, false));
    CHECK(refused.stats.startupFailed);
    CHECK_FALSE(refused.stats.transportAllowsFeed);
    CHECK_FALSE(refused.stats.feedReady);
}

TEST_CASE("adapter contract: pause closes feedReady and only an accepted resume reopens it") {
    DispatchFixture f;
    f.registerLoad(1);
    REQUIRE(f.loadCompleted(1).wantPlay);
    REQUIRE(f.dispatch.admitPlay(1));
    REQUIRE(f.dispatch.commitPlay(1, true));
    REQUIRE(f.stats.feedReady);
    // PAUSED: the transport closes, so nothing is fed while paused.
    (void)f.dispatch.onEvent(1, player::CallbackEvent::Paused, 0, "PAUSED", 0, "", 1000);
    CHECK_FALSE(f.stats.transportAllowsFeed);
    CHECK_FALSE(f.stats.feedReady);
    // A resume whose Play was refused leaves it closed...
    player::onResumePlayReturn(f.stats, false);
    CHECK_FALSE(f.stats.feedReady);
    // ...and only an accepted resume reopens it.
    player::onResumePlayReturn(f.stats, true);
    CHECK(f.stats.feedReady);
    // Teardown closes it for good: no later callback reopens it.
    (void)f.dispatch.onEvent(1, player::CallbackEvent::UnloadCompleted, 0, "UNLOADCOMPLETED", 0,
                              "", 1000);
    CHECK_FALSE(f.stats.transportAllowsFeed);
    CHECK_FALSE(f.stats.feedReady);
}
