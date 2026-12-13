#include <doctest.h>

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
