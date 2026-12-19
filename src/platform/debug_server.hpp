#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "ui/input.hpp"

namespace platform {
class Recorder;
}

// Minimal debug API server (M0 Task 6; reworks the Task 5 skeleton that
// lived here — kept in src/platform/ rather than the brief's src/debugapi/
// so there is exactly one server, on the device port 9999).
//
//   GET  /state       -> JSON {route, focusedElement, elements[], player,
//                              log[] (last 50), state, width, height,
//                              frames, presentErrors, sources{outcome,
//                              durable, count, selectedIndex, error}}
//   GET  /screenshot  -> PNG via the screenshot provider
//   POST /input       -> {"key":"up|down|left|right|enter|back|longpress"}
//                        routes to the app key admission handler; the
//                        response is an admission (200 + queued + id), never
//                        a claim that the key was applied.
//   GET  /commands/{id} -> {"id":n,"state":"pending|applied|session-only|
//                            durability-uncertain|no-effect|rejected|
//                            cancelled|expired","error":...,
//                            "routeGeneration":n|null,"durable":bool|null}
//                         `durable` is derived from the state name: only
//                         "applied" certifies storage.
//   GET  /diagnostics?seconds=<n> -> {schemaVersion, bootId, build, capture,
//                                     state, events[], samples[], metrics,
//                                     recorder, clockAnchors, critical[]}
//                         (seconds defaults to 60, capped at 180)
//   GET  /events?since=<seq>&limit=<n>&bootId=<id> -> {schemaVersion, bootId,
//                         oldestSeq, latestSeq, nextSince, hasMore, gap,
//                         producerDrops, events[]}; 409 on a boot change
//   GET  /frame-budget?run=<id>&seconds=<n> -> the immutable frame-budget
//                         snapshot published for that run; 404 when unknown
//                         or expired. The same object rides in /state's
//                         player.frameBudget.
//
// Gating: the server starts only when enabled AND a token is set
// (flag file + token file; LAN bind additionally needs the second flag
// file). Inert by default: no env var substitutes for the files
// (SILO_DEBUG_DIR/SILO_DEBUG_PORT in main.cpp only relocate the files /
// port). Every request needs the token
// (Authorization: Bearer <t> or X-Debug-Token: <t>) or it gets 401.

namespace ui {
struct Element;
}

namespace debugapi {

struct Config {
    bool enabled = false;
    std::string token;
    bool lan = false;
    uint16_t port = 1997; // host tunnel port; device main() overrides to 9999
    // How long an admitted command id stays answerable; older admissions are
    // dropped so /commands retention cannot grow without bound.
    std::chrono::seconds commandRetention{600};
    // LAN bind only with the second flag (lan) AND a token set.
    bool bindAny() const { return lan && !token.empty(); }
};

// Read flag/token/lan files (missing file = absent; token file trimmed).
// enabled = flag present && token non-empty (fail closed).
Config loadConfig(const std::string& flagPath, const std::string& tokenPath,
                  const std::string& lanFlagPath, uint16_t port);

struct Element {
    std::string type, id, text;
    int x = 0, y = 0, w = 0, h = 0;
    bool visible = true;
    std::optional<std::string> parentId; // nullopt for the root
};

// Appends one ui tree to a /state element list in preorder. Every route and the
// player overlay publish through this one projection, so the schema (and the
// redaction of pasted links in element text) has a single spelling.
void appendElementTree(const ui::Element& root, std::vector<Element>& out);

// Resume state of the current attempt. An offer is a request the viewer has
// not answered yet, never a decision already taken: `decision` is null until
// an offer exists, "pending" while it is on screen and the chosen answer after
// that. A remembered position is only ever used when the resource identity is
// known (`identityKnown`), so an unproven source never resumes, and
// `identityStrength` says what that identity is worth: "verified", "uncertain"
// (a length-only match, offered as an explicitly uncertain question) or
// "unknown" (no offer at all).
struct ResumeState {
    bool identityKnown = false;
    std::string identityStrength = "unknown";
    std::optional<std::int64_t> offeredPositionNs;
    std::optional<std::string> decision;
    bool watched = false;
};

// Chapter position of the current attempt. `currentIndex` is the chapter the
// observed position is inside, `requestedIndex` the chapter the viewer last
// asked for; they stay separate facts (a seek lands on a keyframe).
struct ChapterState {
    int count = 0;
    std::optional<int> currentIndex;
    std::optional<int> requestedIndex;
};

struct UiState {
    bool hudVisible = false;
    // The overlay the player has open: "none", "chapters", "audio",
    // "subtitles", "subtitle-options" or "recovery".
    std::string hudMenu = "none";
    // The top input layer that actually owns keys/focus: "none", "hud",
    // "chapters", "audio", "subtitles", "subtitle-options", "recovery",
    // "resume" or "exit-confirm". Its focus is published in topLayerFocus (and
    // focusedElement), never the suppressed layer underneath.
    std::string topLayer = "none";
    std::string topLayerFocus;
    std::optional<ChapterState> chapter; // null when the attempt has no chapters
};

// Which text backend actually painted the last frame, and why the baked
// bitmap font was used instead (`fallbackReason` is null when FreeType drew).
struct FontState {
    std::string backend = "bitmap";
    std::optional<std::string> fallbackReason = "no text engine";
};

// The last committed source mutation, as the store that performed it reported
// it. The durable bit travels with it, so /state cannot certify a session-only
// or uncertain mutation as stored. `outcome` is "none" until one has landed.
struct SourcesState {
    std::string outcome = "none"; // sourceOutcomeName(), or "none"
    bool durable = false;
    int count = 0;
    int selectedIndex = -1;
    std::string error;
};

// Typed input-surface counters that /state places under player.remote. Kept
// typed on the frame-published snapshot so the frame thread never parses or
// re-serializes the player JSON to attach them; the HTTP reader composes them.
struct RemoteState {
    bool present = false;
    uint64_t rawEvents = 0;
    uint64_t semanticEvents = 0;
    uint64_t keyboardEnters = 0;
    uint64_t keyboardLeaves = 0;
    uint64_t keyboardOtherSurface = 0;
    int seats = 0;
    int keyboards = 0;
    int lastKeySeat = 0;
    uint64_t keyMask = 0;
    bool keyboardPresent = false;
    std::vector<int> recentCodes;
};

// Snapshot the (future) UI fills; M0 fills the hello state. `player` is a
// raw JSON object string ({} in M0). Backward-compatible Task 5 fields
// (state/width/height/frames/presentErrors) ride along.
struct State {
    std::string route = "hello";
    std::string focusedElement;
    // Rails drawn by the active screen (Home only), in screen order.
    std::vector<std::string> rails;
    std::vector<Element> elements;
    std::string player = "{}";
    RemoteState remote;
    std::string qaRefusal;
    std::vector<std::string> log;
    std::string state = "hello";
    int width = 1920;
    int height = 1080;
    uint64_t frames = 0;
    uint64_t presentErrors = 0;
    ResumeState resume;
    UiState ui;
    FontState font;
    SourcesState sources;
    // Where durable state lives, and why when it does not. A device that cannot
    // persist anything must be able to say so on one query, without a rebuild.
    struct StoreState {
        bool durable = false;
        // Bounded, path-collapsed reason (never a full account path).
        std::string reason = "unknown";
        // Every location the resolver probes, with its own outcome: a device
        // that persists nothing names which ones it may not use.
        std::vector<std::string> candidates;
    } stateStore;
};

class Server {
public:
    // Bounded retention of admitted command ids (see /commands): at most this
    // many ids are remembered, and only for Config::commandRetention.
    static constexpr std::size_t kMaxRetainedCommands = 256;

    ~Server();
    Server(const Server&) = delete;
    Server& operator=(const Server&) = delete;
    Server(); // out-of-line: Impl is complete only in the .cpp

    // Providers must be set before start(). The screenshot provider is
    // invoked on whichever thread calls serviceScreenshot() (the frame
    // thread on device, so EGL stays affine); the state/key providers are
    // invoked on the server thread.
    void setStateProvider(std::function<State()> fn) { stateProvider_ = std::move(fn); }
    // Frame-owned value publication (preferred over the provider above).
    void publishState(State state);
    void setScreenshotProvider(std::function<bool(std::string&)> fn) { screenshotProvider_ = std::move(fn); }
    // Returns the admission for POST /input: accepted means queued by the
    // frame-owned handler, never applied. id is what GET /commands/{id} polls;
    // error is a refusal reason (never the submitted payload).
    struct CommandAck {
        bool accepted = false;
        std::uint64_t id = 0;
        std::string error;
    };
    // The one /input admission function: response is
    // {"queued":true,"id":n,"key":...} so the caller can poll the result.
    void setKeySubmitHandler(std::function<CommandAck(ui::RemoteKey)> fn) {
        keySubmitHandler_ = std::move(fn);
    }
    // The /text admission function: response is
    // {"queued":true,"id":n,"textLength":k,"done":bool}. The payload is never
    // echoed, logged, or carried in a refusal reason.
    void setTextHandler(std::function<CommandAck(const std::string&, bool)> fn) {
        textHandler_ = std::move(fn);
    }
    // POST /sources {"url": ...} | {"remove": ...} enqueues a frame-thread
    // command; the HTTP response is an admission (202 + command id), never a
    // claim that the mutation happened.
    void setSourceHandler(std::function<CommandAck(const std::string&, bool add)> handler) {
        sourceHandler_ = std::move(handler);
    }
    // POST /open {"url": ...} opens an already-saved source by exact URI: the
    // same admission a selected row uses, so QA and measurements do not have to
    // drive focus. The reply is an admission (202 + command id), never a claim
    // that playback started; /state remains the only evidence of that.
    void setOpenHandler(std::function<CommandAck(const std::string&)> handler) {
        openHandler_ = std::move(handler);
    }
    // JSON for GET /commands/{id}: {"id":n,"state":...,"error":...,
    // "routeGeneration":n}. Empty string when the provider has no result; the
    // server then answers "pending" for an id it admitted itself and 404 for an
    // id it never saw. The durable bit is the server's own projection of the
    // state name, so a provider cannot certify a session-only mutation.
    void setCommandLookup(std::function<std::string(std::uint64_t)> fn) {
        commandLookup_ = std::move(fn);
    }
    // The recorder the diagnostics endpoints serve. Unset (the default, and
    // the device's wiring) is the process recorder platform::recorder().
    void setRecorder(platform::Recorder* recorder) { recorder_ = recorder; }
    // Optional observer invoked on the HTTP reader thread around snapshot
    // serialization, outside the publication lock. Test seam for proving a
    // slow reader cannot block frame-thread publishState().
    void setStateSerializeObserver(std::function<void()> fn) {
        stateSerializeObserver_ = std::move(fn);
    }

    bool start(const Config& cfg);
    // Non-blocking cancellation for bounded shutdown: stops accepting,
    // resolves/cancels a pending screenshot capture, and closes the listener
    // without joining handlers. Call pollStop() (non-blocking) until it
    // finalizes, or stop() for the legacy unbounded drain.
    void requestStop();
    bool stopSettled() const;
    bool pollStop();
    bool stopWithin(std::chrono::milliseconds budget);
    void stop();
    bool running() const { return running_.load(); }
    uint16_t port() const { return boundPort_; } // actual bound port (cfg.port==0 -> ephemeral)

    // Frame-loop hook: if a /screenshot request is pending, capture now
    // (calling thread) and hand the PNG to the HTTP worker thread. No-op else.
    void serviceScreenshot();
    void logLine(std::string line);

private:
    bool captureViaFrameThread(std::string& pngOut);
    std::string stateJson();
    platform::Recorder& rec();
    std::string diagnosticsJson(int seconds);
    // status is set on a refusal (400 bad cursor/limit, 409 boot change).
    std::string eventsJson(bool haveSince, std::uint64_t since, std::size_t limit,
                           const std::string& bootRequest, int* status);
    // RAII in-flight-handler count: stop() drains these before impl_
    // is reset, so a handler blocked in captureViaFrameThread (<=2 s)
    // can never touch a freed Impl.
    struct InflightGuard {
        explicit InflightGuard(Server* s);
        ~InflightGuard();
        Server* self_;
    };
    void enterHandler();
    void exitHandler();
    mutable std::mutex inflightMutex_;
    std::condition_variable inflightCv_;
    int inflight_ = 0;

    // Admitted ids + admission time only (no payloads, no queue): enough for
    // /commands to tell "pending, not yet reported" from "never issued".
    struct Admission {
        std::uint64_t id = 0;
        std::chrono::steady_clock::time_point at;
    };
    void recordAdmission(std::uint64_t id);
    bool admissionKnown(std::uint64_t id);
    std::mutex admissionMutex_;
    std::deque<Admission> admissions_;

    struct Impl;
    std::unique_ptr<Impl> impl_; // httplib::Server (transport in .cpp only)
    Config cfg_;
    uint16_t boundPort_ = 0;
    std::atomic<bool> running_{false};
    std::atomic<bool> threadDone_{true};
    std::atomic<bool> stopRequested_{false};
    bool stopFinalized_{false};
    std::mutex stopMutex_;
    std::thread thread_;

    std::function<State()> stateProvider_;
    std::mutex stateMutex_;
    // Immutable published snapshot: publish swaps the shared_ptr under a very
    // short lock; readers copy only the pointer and serialize unlocked.
    std::shared_ptr<const State> published_;
    std::function<void()> stateSerializeObserver_;
    std::function<bool(std::string&)> screenshotProvider_;
    std::function<CommandAck(ui::RemoteKey)> keySubmitHandler_;
    std::function<CommandAck(const std::string&, bool)> textHandler_;
    std::function<CommandAck(const std::string&, bool)> sourceHandler_;
    std::function<CommandAck(const std::string&)> openHandler_;
    std::function<std::string(std::uint64_t)> commandLookup_;
    platform::Recorder* recorder_ = nullptr;

    std::mutex logMutex_;
    std::deque<std::string> log_; // last 50 lines, server-side

    std::mutex shotMutex_;
    std::condition_variable shotCv_;
    bool shotPending_ = false;
    bool shotReady_ = false;
    bool shotOk_ = false;
    std::string shotPng_;
    // Generation per /screenshot request: serviceScreenshot delivers
    // only to shotPendingGen_, and a waiter accepts only shotReadyGen_
    // == its own generation, so a superseded/timed-out request can
    // never receive a stale PNG.
    uint64_t shotGen_ = 0;
    uint64_t shotPendingGen_ = 0;
    uint64_t shotReadyGen_ = 0;
    bool shotStopping_ = false;
};

} // namespace debugapi
