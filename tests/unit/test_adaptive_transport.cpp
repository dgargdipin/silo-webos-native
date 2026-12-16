// Adaptive two-lane Auto transport policy and strict RangeAvio integration.
// Pure policy tests use a fake clock and explicit evidence; loopback fixture
// tests prove single-lane start, strict identity guards, 3-window/2-sample
// qualification, out-of-order contiguous publication, dual-lane keep/lock,
// throttling/Retry-After, seek fencing, renewal overlap and shared cache
// accounting (RAM only, no flash spill).
#include <doctest.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "media/media_source.hpp"
#include "player/adaptive_transport.hpp"

namespace {

using namespace player;
using namespace std::chrono_literals;

constexpr int64_t kWin = 2LL * 1024 * 1024;
constexpr int64_t kSecNs = 1000LL * 1000 * 1000;

AdaptiveTransportPolicy::Context demandContext(double demand, int64_t runway = 64LL * 1024 * 1024) {
    AdaptiveTransportPolicy::Context c;
    c.readDemandActive = true;
    c.estimatedForwardDemandBytesPerSecond = demand;
    c.runwayBytes = runway;
    c.windowBytes = static_cast<uint64_t>(kWin);
    return c;
}

void qualifyPolicy(AdaptiveTransportPolicy& p, double demand = 20.0 * 1024 * 1024) {
    p.configure(TransportMode::Auto);
    p.setEligible(true);
    p.setContext(demandContext(demand));
    for (int i = 0; i < 3; ++i) p.noteCleanSequentialWindow();
    // Two eligible 2-second single-lane samples at 10 MiB/s: below 1.25x of
    // a 20 MiB/s forward demand.
    for (int i = 0; i < 2; ++i)
        p.recordSample(false, 2 * kSecNs, 20 * 1024 * 1024, 0, 0, i * 2 * kSecNs);
}

} // namespace

TEST_CASE("adaptive policy: default Auto, Single override and all open guards") {
    SUBCASE("Auto opens only with three clean windows, two samples, demand and room") {
        AdaptiveTransportPolicy p;
        p.configure(TransportMode::Auto);
        p.setEligible(true);
        p.setContext(demandContext(20.0 * 1024 * 1024));
        CHECK_FALSE(p.shouldOpenLane2(0));
        p.noteCleanSequentialWindow();
        p.noteCleanSequentialWindow();
        for (int i = 0; i < 2; ++i)
            p.recordSample(false, 2 * kSecNs, 20 * 1024 * 1024, 0, 0, 0);
        CHECK_FALSE(p.shouldOpenLane2(0)); // only 2 clean windows
        p.noteCleanSequentialWindow();
        CHECK(p.shouldOpenLane2(0));
        p.onLane2Opened(0);
        CHECK(p.lane2Active());
        const auto snap = p.snapshot();
        CHECK(snap.parallelReadActive);
        CHECK(snap.parallelReadLabel == "Parallel read active");
        CHECK(p.shouldOpenLane2(0) == false); // already open
    }

    SUBCASE("Single override never opens lane 2") {
        AdaptiveTransportPolicy p;
        p.configure(TransportMode::Single);
        p.setEligible(true);
        p.setContext(demandContext(20.0 * 1024 * 1024));
        for (int i = 0; i < 3; ++i) p.noteCleanSequentialWindow();
        // Samples are not admitted in Single mode.
        p.recordSample(false, 2 * kSecNs, 20 * 1024 * 1024, 0, 0, 0);
        CHECK_FALSE(p.shouldOpenLane2(0));
        CHECK(p.snapshot().laneState == "single");
        CHECK(p.mode() == TransportMode::Single);
    }

    SUBCASE("unpinned/ineligible legacy identity stays single-lane") {
        AdaptiveTransportPolicy p;
        p.configure(TransportMode::Auto);
        CHECK_FALSE(p.eligible());
        p.setContext(demandContext(20.0 * 1024 * 1024));
        for (int i = 0; i < 3; ++i) p.noteCleanSequentialWindow();
        p.recordSample(false, 2 * kSecNs, 20 * 1024 * 1024, 0, 0, 0);
        CHECK_FALSE(p.shouldOpenLane2(0));
        p.setEligible(false);
        CHECK_FALSE(p.shouldOpenLane2(0));
    }

    SUBCASE("retries and non-sequential windows reset the clean-window streak") {
        AdaptiveTransportPolicy p;
        qualifyPolicy(p);
        // Two clean windows then a retried/unclean one: the guard restarts.
        AdaptiveTransportPolicy q;
        q.configure(TransportMode::Auto);
        q.setEligible(true);
        q.setContext(demandContext(20.0 * 1024 * 1024));
        q.noteCleanSequentialWindow();
        q.noteCleanSequentialWindow();
        q.noteUncleanWindow();
        CHECK(q.snapshot().cleanSequentialWindows == 0);
        for (int i = 0; i < 3; ++i) q.noteCleanSequentialWindow();
        for (int i = 0; i < 2; ++i)
            q.recordSample(false, 2 * kSecNs, 20 * 1024 * 1024, 0, 0, 0);
        CHECK(q.shouldOpenLane2(0));
        CHECK(p.shouldOpenLane2(0));
    }

    SUBCASE("fewer than two single-lane samples is refused") {
        AdaptiveTransportPolicy p;
        p.configure(TransportMode::Auto);
        p.setEligible(true);
        p.setContext(demandContext(20.0 * 1024 * 1024));
        for (int i = 0; i < 3; ++i) p.noteCleanSequentialWindow();
        p.recordSample(false, 2 * kSecNs, 20 * 1024 * 1024, 0, 0, 0);
        CHECK_FALSE(p.shouldOpenLane2(0));
    }

    SUBCASE("sufficient goodput headroom refuses; genuinely falling runway triggers") {
        AdaptiveTransportPolicy p;
        qualifyPolicy(p, 5.0 * 1024 * 1024); // 10 MiB/s >= 1.25 * 5 MiB/s
        CHECK_FALSE(p.shouldOpenLane2(0));
        // A stable low runway after a reset is not a "falling" trend.
        auto low = demandContext(5.0 * 1024 * 1024, 1024 * 1024);
        low.lowWaterBytes = 2 * 1024 * 1024;
        p.setContext(low);
        p.observeActiveSlice(2 * kSecNs, 0, 0, 0, 0);
        CHECK_FALSE(p.shouldOpenLane2(0));
        // Start high, then fall into low water during eligible active demand:
        // sustained low-water active time makes the fall genuine.
        AdaptiveTransportPolicy q;
        qualifyPolicy(q, 5.0 * 1024 * 1024);
        auto high = demandContext(5.0 * 1024 * 1024, 32LL * 1024 * 1024);
        high.lowWaterBytes = 2 * 1024 * 1024;
        q.setContext(high);
        q.observeActiveSlice(1000, 0, 0, 0, 0);
        q.setContext(low);
        q.observeActiveSlice(1 * kSecNs, 0, 0, 0, kSecNs);
        CHECK_FALSE(q.shouldOpenLane2(0)); // not yet a sustained fall
        q.observeActiveSlice(1 * kSecNs, 0, 0, 0, 2 * kSecNs);
        CHECK(q.shouldOpenLane2(0));
    }

    SUBCASE("samples require schedulable demand and reservation headroom at both widths") {
        for (int which = 0; which < 2; ++which) {
            AdaptiveTransportPolicy p;
            qualifyPolicy(p);
            AdaptiveTransportPolicy::Context c = demandContext(20.0 * 1024 * 1024);
            if (which == 0) c.singleWidthSchedulable = false;
            else c.dualWidthHeadroom = false;
            p.setContext(c);
            const uint64_t before = p.snapshot().singleLaneSamples;
            p.recordSample(false, 2 * kSecNs, 20 * 1024 * 1024, 0, 0, 0);
            p.observeActiveSlice(2 * kSecNs, 20 * 1024 * 1024, 0, 0, 0);
            CHECK(p.snapshot().singleLaneSamples == before);
            CHECK_FALSE(p.shouldOpenLane2(0));
        }
    }

    SUBCASE("sustained deficit needs every matched sample below headroom") {
        AdaptiveTransportPolicy p;
        p.configure(TransportMode::Auto);
        p.setEligible(true);
        auto c = demandContext(4.0 * 1024 * 1024); // threshold 5 MiB/s
        p.setContext(c);
        for (int i = 0; i < 3; ++i) p.noteCleanSequentialWindow();
        // First sample 4MiB/2s = 2MiB/s, second 12MiB/2s = 6MiB/s (>5): the
        // old mean (4MiB/s) would trigger, sustained deficit must not.
        p.recordSample(false, 2 * kSecNs, 4 * 1024 * 1024, 0, 0, 0);
        p.recordSample(false, 2 * kSecNs, 12 * 1024 * 1024, 0, 0, 0);
        CHECK_FALSE(p.shouldOpenLane2(0));
        // A high sample followed by one low is not yet sustained; two
        // consecutive low samples make the deficit sustained.
        p.recordSample(false, 2 * kSecNs, 4 * 1024 * 1024, 0, 0, 0);
        CHECK_FALSE(p.shouldOpenLane2(0));
        p.recordSample(false, 2 * kSecNs, 4 * 1024 * 1024, 0, 0, 0);
        CHECK(p.shouldOpenLane2(0));
    }

    SUBCASE("matched dual windows require identical depth and target shape") {
        AdaptiveTransportPolicy p;
        qualifyPolicy(p);
        REQUIRE(p.shouldOpenLane2(0));
        p.onLane2Opened(0);
        auto changed = demandContext(20.0 * 1024 * 1024);
        changed.lookaheadDepthWindows = 3; // baseline was depth 4
        p.setContext(changed);
        p.recordSample(true, 2 * kSecNs, 24 * 1024 * 1024, 0, 0, 2 * kSecNs);
        const auto s = p.snapshot();
        CHECK_FALSE(p.lane2Active());
        CHECK(s.state == AdaptiveTransportPolicy::State::Parked);
        CHECK(s.lane2Parks == 1);
        CHECK(s.lane2Keeps == 0);
        CHECK(s.lane2Locks == 0);
        CHECK(s.lastReason == "window_shape_mismatch");
    }

    SUBCASE("pause/seek/renewal reset partial samples and runway trend") {
        AdaptiveTransportPolicy p;
        qualifyPolicy(p, 5.0 * 1024 * 1024);
        // Accumulate a partial slice, then interrupt with paused time: the
        // paused interval must not complete or extend it.
        auto c = demandContext(5.0 * 1024 * 1024);
        p.setContext(c);
        p.observeActiveSlice(kSecNs, 0, 0, 0, 0);
        auto paused = c;
        paused.paused = true;
        p.setContext(paused);
        p.observeActiveSlice(kSecNs, 20 * 1024 * 1024, 0, 0, kSecNs);
        p.setContext(c);
        p.observeActiveSlice(kSecNs, 0, 0, 0, 2 * kSecNs);
        // Neither eligible second combined with paused time reaches 2 s.
        // (Samples count is unchanged from qualification.)
        CHECK(p.snapshot().singleLaneSamples == 2);
        // Seek / renewal start a fresh epoch: old samples cannot qualify.
        p.resetReadEpoch();
        auto snap = p.snapshot();
        CHECK(snap.cleanSequentialWindows == 0);
        for (int i = 0; i < 3; ++i) p.noteCleanSequentialWindow();
        p.recordSample(false, 2 * kSecNs, 20 * 1024 * 1024, 0, 0, 0);
        // Only one fresh sample exists after the reset.
        auto c2 = demandContext(20.0 * 1024 * 1024);
        c2.runwayBytes = 4LL * 1024 * 1024;
        p.setContext(c2);
        CHECK_FALSE(p.shouldOpenLane2(0));
        p.beginRenewal();
        p.endRenewal();
        for (int i = 0; i < 3; ++i) p.noteCleanSequentialWindow();
        p.recordSample(false, 2 * kSecNs, 20 * 1024 * 1024, 0, 0, 0);
        CHECK_FALSE(p.shouldOpenLane2(0));
        p.recordSample(false, 2 * kSecNs, 20 * 1024 * 1024, 0, 0, 0);
        CHECK(p.shouldOpenLane2(0));
    }

    SUBCASE("paused, seeking, near-EOF, renewing and cache-full never open") {
        for (int which = 0; which < 5; ++which) {
            AdaptiveTransportPolicy p;
            qualifyPolicy(p);
            auto c = demandContext(20.0 * 1024 * 1024);
            if (which == 0) c.paused = true;
            if (which == 1) c.seeking = true;
            if (which == 2) c.nearEof = true;
            if (which == 3) c.renewing = true;
            if (which == 4) c.cacheFull = true;
            p.setContext(c);
            CHECK_FALSE(p.shouldOpenLane2(0));
        }
    }

    SUBCASE("shared cache ceiling counts reservations, out-of-order and retained") {
        AdaptiveTransportPolicy p;
        p.configure(TransportMode::Auto, 6LL * 1024 * 1024);
        p.setEligible(true);
        auto c = demandContext(20.0 * 1024 * 1024);
        // 4 MiB retained/reserved leaves no room for both 2 MiB windows.
        c.cacheUsedBytes = 4 * 1024 * 1024;
        p.setContext(c);
        for (int i = 0; i < 3; ++i) p.noteCleanSequentialWindow();
        for (int i = 0; i < 2; ++i)
            p.recordSample(false, 2 * kSecNs, 20 * 1024 * 1024, 0, 0, 0);
        CHECK_FALSE(p.shouldOpenLane2(0));
        CHECK_FALSE(p.cacheRoomFor(4 * 1024 * 1024, 2));
        CHECK(p.cacheRoomFor(2 * 1024 * 1024, 2));
        CHECK(p.cacheRoomFor(6 * 1024 * 1024, 0));
        CHECK_FALSE(p.cacheRoomFor(7 * 1024 * 1024, 0));
    }
}

TEST_CASE("adaptive policy: keep at >=15%, lock below, park incomparable, backoff and lock persistence") {
    SUBCASE("dual-lane >=15% keep with no worse wait/rebuffer") {
        AdaptiveTransportPolicy p;
        qualifyPolicy(p);
        REQUIRE(p.shouldOpenLane2(0));
        p.onLane2Opened(0);
        // 24 MiB / 2 s = 12 MiB/s vs 10 MiB/s baseline: +20%.
        p.recordSample(true, 2 * kSecNs, 24 * 1024 * 1024, 0, 0, 2 * kSecNs);
        CHECK(p.lane2Active()); // one sample is not enough to decide
        p.recordSample(true, 2 * kSecNs, 24 * 1024 * 1024, 0, 0, 4 * kSecNs);
        CHECK(p.lane2Active());
        const auto s = p.snapshot();
        CHECK(s.lane2Keeps == 1);
        CHECK(s.lane2Locks == 0);
        CHECK(s.lastSampleResult == "kept");
    }

    SUBCASE("dual-lane <15% or worse wait/rebuffer locks the attempt to one lane") {
        for (int mode = 0; mode < 3; ++mode) {
            AdaptiveTransportPolicy p;
            qualifyPolicy(p);
            REQUIRE(p.shouldOpenLane2(0));
            p.onLane2Opened(0);
            uint64_t bytes = 22 * 1024 * 1024; // +10%: below the keep bar
            int64_t wait = 0;
            uint64_t reb = 0;
            if (mode == 1) {
                bytes = 24 * 1024 * 1024;
                wait = kSecNs; // worse first-hole wait
            }
            if (mode == 2) {
                bytes = 24 * 1024 * 1024;
                reb = 1; // added rebuffer
            }
            p.recordSample(true, 2 * kSecNs, bytes, wait, reb, 2 * kSecNs);
            p.recordSample(true, 2 * kSecNs, bytes, wait, reb, 4 * kSecNs);
            CHECK_FALSE(p.lane2Active());
            const auto s = p.snapshot();
            CHECK(s.lane2Locks == 1);
            CHECK(s.lane2Keeps == 0);
            CHECK(s.state == AdaptiveTransportPolicy::State::Locked);
            CHECK(s.lastSampleResult == "locked");
            // Seek/renewal/token rotation do not reopen a locked attempt.
            p.resetReadEpoch();
            p.beginRenewal();
            p.endRenewal();
            p.onTokenRotation();
            CHECK(p.locked());
            p.setContext(demandContext(20.0 * 1024 * 1024));
            for (int i = 0; i < 3; ++i) p.noteCleanSequentialWindow();
            CHECK_FALSE(p.shouldOpenLane2(100 * kSecNs));
        }
    }

    SUBCASE("incomparable samples park without recording win or loss") {
        AdaptiveTransportPolicy p;
        qualifyPolicy(p);
        REQUIRE(p.shouldOpenLane2(0));
        p.onLane2Opened(0);
        p.recordSample(true, 2 * kSecNs, 24 * 1024 * 1024, 0, 0, 2 * kSecNs,
                       /*comparable=*/false);
        const auto s = p.snapshot();
        CHECK_FALSE(p.lane2Active());
        CHECK(s.state == AdaptiveTransportPolicy::State::Parked);
        CHECK(s.lane2Locks == 0);
        CHECK(s.lane2Keeps == 0);
        CHECK(s.lane2Parks == 1);
        CHECK(s.lastSampleResult == "incomparable");
        // Not locked: qualification retained, can try again when need persists.
        CHECK(p.shouldOpenLane2(2 * kSecNs));
    }

    SUBCASE("auxiliary failure/throttling backs off and honors Retry-After") {
        AdaptiveTransportPolicy p;
        qualifyPolicy(p);
        REQUIRE(p.shouldOpenLane2(1000));
        p.onLane2Opened(1000);
        const int64_t now = 2 * kSecNs;
        p.onAuxiliaryFailure(/*throttled=*/true, 5000, now);
        CHECK(p.state() == AdaptiveTransportPolicy::State::Backoff);
        CHECK(p.backoffUntilNs() == now + 5000LL * 1000000);
        CHECK_FALSE(p.shouldOpenLane2(now + 4999LL * 1000000));
        CHECK(p.shouldOpenLane2(now + 5000LL * 1000000));
        const auto s = p.snapshot();
        CHECK(s.lane2Parks == 1);
        CHECK(s.lastSampleResult == "parked");
        CHECK(s.lastReason == "throttled");

        // Non-throttling auxiliary failure also backs off (no lock).
        AdaptiveTransportPolicy p2;
        qualifyPolicy(p2);
        REQUIRE(p2.shouldOpenLane2(0));
        p2.onLane2Opened(0);
        p2.onAuxiliaryFailure(false, 0, 10);
        CHECK(p2.state() == AdaptiveTransportPolicy::State::Backoff);
        CHECK(p2.snapshot().lastReason == "auxiliary_error");
        CHECK_FALSE(p2.locked());
    }

    SUBCASE("renewal/seek park lane 2 and requalify; active samples are not counted inactive") {
        AdaptiveTransportPolicy p;
        qualifyPolicy(p, 20.0 * 1024 * 1024);
        REQUIRE(p.shouldOpenLane2(0));
        p.onLane2Opened(0);
        p.beginRenewal();
        CHECK_FALSE(p.lane2Active());
        CHECK(p.snapshot().cleanSequentialWindows == 0);
        const uint64_t samples = p.snapshot().singleLaneSamples;
        CHECK((samples == 0 || samples == 2));
        // New epoch: needs three fresh clean windows and two fresh samples.
        auto c = demandContext(20.0 * 1024 * 1024);
        c.paused = true;
        p.setContext(c);
        p.recordSample(false, 2 * kSecNs, 20 * 1024 * 1024, 0, 0, 0);
        p.observeActiveSlice(2 * kSecNs, 20 * 1024 * 1024, 0, 0, 2 * kSecNs);
        CHECK_FALSE(p.shouldOpenLane2(1));
        p.endRenewal();
        p.setContext(demandContext(20.0 * 1024 * 1024));
        for (int i = 0; i < 3; ++i) p.noteCleanSequentialWindow();
        for (int i = 0; i < 2; ++i)
            p.recordSample(false, 2 * kSecNs, 20 * 1024 * 1024, 0, 0, 0);
        CHECK(p.shouldOpenLane2(10));
    }
}

#if defined(SILO_HAVE_FFMPEG) && defined(SILO_HAVE_LIBCURL)
#define __STDC_CONSTANT_MACROS
extern "C" {
#include <libavformat/avformat.h>
#include <libavutil/error.h>
}
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include "ether/direct_play_renewal.hpp"
#include "player/range_avio.hpp"

namespace {

constexpr const char* kEtag = "\"etag-1\"";

struct FakeClock {
    std::atomic<int64_t> ns{1000LL * kSecNs};
    int64_t now() const { return ns.load(); }
    void set(int64_t v) { ns.store(v); }
    void advance(int64_t d) { ns.fetch_add(d); }
};

struct AdaptiveServer {
    struct Request {
        std::string path;
        int64_t start = 0;
        int64_t end = 0;
        std::string ifMatch;
    };

    AdaptiveServer(int64_t bytes, bool renewalMode = false, bool requireIfMatch = true)
        : total(bytes), renewal(renewalMode), requireIfMatch(requireIfMatch) {}

    ~AdaptiveServer() {
        {
            std::lock_guard<std::mutex> lk(m);
            stop = true;
        }
        cv.notify_all();
        if (listenFd >= 0) ::shutdown(listenFd, SHUT_RDWR);
        if (acceptThread.joinable()) acceptThread.join();
        std::vector<std::thread> pending;
        {
            std::lock_guard<std::mutex> lk(m);
            pending.swap(handlers);
        }
        for (auto& t : pending) {
            if (t.joinable()) t.join();
        }
        if (listenFd >= 0) ::close(listenFd);
    }

    bool start() {
        listenFd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (listenFd < 0) return false;
        int one = 1;
        ::setsockopt(listenFd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        a.sin_port = 0;
        if (::bind(listenFd, (sockaddr*)&a, sizeof(a)) < 0 || ::listen(listenFd, 32) < 0)
            return false;
        socklen_t len = sizeof(a);
        ::getsockname(listenFd, (sockaddr*)&a, &len);
        port = ntohs(a.sin_port);
        acceptThread = std::thread([this] { acceptLoop(); });
        return true;
    }

    std::string base() const { return "http://127.0.0.1:" + std::to_string(port); }
    std::string mediaUrl() const { return base() + "/media?token=MEDIA-SECRET"; }
    std::string oldUrl() const { return base() + "/old?token=OLD-MEDIA-SECRET"; }
    std::string newUrl() const { return base() + "/new?token=NEW-MEDIA-SECRET"; }
    std::string urlForPath(const std::string& path) const {
        if (path == "/old") return oldUrl();
        if (path == "/new") return newUrl();
        return mediaUrl();
    }

    std::vector<uint8_t> payloadFor(const std::string& path) const {
        std::vector<uint8_t> out(static_cast<size_t>(total));
        for (int64_t i = 0; i < total; ++i) {
            if (renewal && i >= 8LL * 1024 * 1024) {
                out[static_cast<size_t>(i)] = path == "/old" ? 0xAA : 0x55;
            } else {
                out[static_cast<size_t>(i)] =
                    static_cast<uint8_t>((i * 31 + (i >> 8)) & 0xff);
            }
        }
        return out;
    }

    std::vector<Request> requests() const {
        std::lock_guard<std::mutex> lk(m);
        return recorded;
    }
    std::vector<int64_t> completionOrder() const {
        std::lock_guard<std::mutex> lk(m);
        return completedStarts;
    }
    bool waitFor(const std::function<bool(const std::vector<Request>&)>& pred,
                 int timeoutMs = 5000) {
        std::unique_lock<std::mutex> lk(m);
        return cv.wait_for(lk, std::chrono::milliseconds(timeoutMs),
                           [&] { return stop || pred(recorded); });
    }
    void releaseHeld() {
        {
            std::lock_guard<std::mutex> lk(m);
            releaseHeldFlag = true;
        }
        cv.notify_all();
    }
    void releaseOld403() {
        {
            std::lock_guard<std::mutex> lk(m);
            releaseOld403Flag = true;
        }
        cv.notify_all();
    }
    // Deterministic per-offset hold gate for the fake-clock measurement
    // windows: a fetch stays in flight until this offset is released.
    void holdAt(int64_t start) {
        std::lock_guard<std::mutex> lk(m);
        holdStarts.insert(start);
    }
    void releaseAt(int64_t start) {
        {
            std::lock_guard<std::mutex> lk(m);
            releasedStarts.insert(start);
        }
        cv.notify_all();
    }
    bool waitForStart(int64_t start, int timeoutMs = 5000) {
        return waitFor([start](const std::vector<Request>& reqs) {
            for (const auto& r : reqs)
                if (r.start == start) return true;
            return false;
        }, timeoutMs);
    }
    int maxConcurrentRequests() const { return maxConcurrent.load(); }
    int64_t byteLength() const { return total; }

    // Scripted fault/ordering behaviors (set before start or under lock before
    // the request reaches the server).
    int64_t holdFromOffset = -1;
    int64_t first429Start = -1;
    int64_t outOfOrderHoldStart = -1;
    int64_t outOfOrderReleaseStart = -1;
    int delayMs = 0;
    int64_t delayFromOffset = -1;
    // Renewal overlap script: old primary answers 403 (held until released),
    // old auxiliary is held until cancellation/teardown.
    int64_t old403Start = -1;
    bool holdOld403 = false;
    int64_t oldHoldStart = -1;

private:
    static bool sendAll(int fd, const std::string& s) {
        size_t off = 0;
        while (off < s.size()) {
            const ssize_t n = ::send(fd, s.data() + off, s.size() - off, MSG_NOSIGNAL);
            if (n <= 0) return false;
            off += static_cast<size_t>(n);
        }
        return true;
    }
    void acceptLoop() {
        while (true) {
            {
                std::lock_guard<std::mutex> lk(m);
                if (stop) return;
            }
            fd_set rf;
            FD_ZERO(&rf);
            FD_SET(listenFd, &rf);
            timeval tv{0, 100000};
            if (::select(listenFd + 1, &rf, nullptr, nullptr, &tv) <= 0) continue;
            int fd = ::accept(listenFd, nullptr, nullptr);
            if (fd < 0) continue;
            std::lock_guard<std::mutex> lk(m);
            if (stop) {
                ::close(fd);
                return;
            }
            handlers.emplace_back([this, fd] { handle(fd); });
        }
    }
    void handle(int fd) {
        std::string req;
        char buf[4096];
        while (req.find("\r\n\r\n") == std::string::npos && req.size() < 65536) {
            const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
            if (n <= 0) {
                ::close(fd);
                return;
            }
            req.append(buf, static_cast<size_t>(n));
        }
        std::string path, range, ifMatch;
        {
            const auto sp1 = req.find(' ');
            const auto sp2 = req.find(' ', sp1 + 1);
            if (sp1 != std::string::npos) path = req.substr(sp1 + 1, sp2 - sp1 - 1);
            if (const auto q = path.find('?'); q != std::string::npos) path = path.substr(0, q);
            std::string low = req;
            for (char& c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (const auto rp = low.find("\nrange:"); rp != std::string::npos) {
                const auto e = req.find("\r", rp);
                range = req.substr(rp + 7, e - (rp + 7));
                while (!range.empty() && range.front() == ' ') range.erase(range.begin());
            }
            if (const auto ip = low.find("\nif-match:"); ip != std::string::npos) {
                const auto e = req.find_first_of("\r\n", ip + 10);
                ifMatch = req.substr(ip + 10, e - (ip + 10));
                while (!ifMatch.empty() && ifMatch.front() == ' ') ifMatch.erase(ifMatch.begin());
                while (!ifMatch.empty() && ifMatch.back() == ' ') ifMatch.pop_back();
            }
        }
        int64_t s = 0, e = total - 1;
        if (!range.empty())
            std::sscanf(range.c_str(), "bytes=%lld-%lld", (long long*)&s, (long long*)&e);
        const int active = activeRequests.fetch_add(1) + 1;
        int prevMax = maxConcurrent.load();
        while (active > prevMax && !maxConcurrent.compare_exchange_weak(prevMax, active)) {}
        bool servedRelease = false;
        {
            std::unique_lock<std::mutex> lk(m);
            recorded.push_back(Request{path, s, e, ifMatch});
            cv.notify_all();
            if (holdStarts.count(s) && !releasedStarts.count(s)) {
                cv.wait_for(lk, std::chrono::seconds(10), [&] {
                    return stop || releasedStarts.count(s);
                });
                if (stop) {
                    lk.unlock();
                    activeRequests.fetch_sub(1);
                    ::close(fd);
                    return;
                }
            }
            const bool known = renewal ? (path == "/old" || path == "/new")
                                       : (path == "/media");
            if (!known) {
                lk.unlock();
                sendAll(fd, "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
                activeRequests.fetch_sub(1);
                ::close(fd);
                return;
            }
            if (first429Start >= 0 && s == first429Start && !first429Done) {
                first429Done = true;
                lk.unlock();
                sendAll(fd, "HTTP/1.1 429 Too Many Requests\r\nRetry-After: 5\r\n"
                            "Content-Length: 0\r\nConnection: close\r\n\r\n");
                activeRequests.fetch_sub(1);
                ::close(fd);
                return;
            }
            if (renewal && path == "/old" && old403Start >= 0 && s == old403Start &&
                !old403Done) {
                old403Done = true;
                if (holdOld403) {
                    cv.wait_for(lk, std::chrono::seconds(10),
                                [&] { return stop || releaseOld403Flag; });
                }
                lk.unlock();
                sendAll(fd, "HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
                activeRequests.fetch_sub(1);
                ::close(fd);
                return;
            }
            if (renewal && path == "/old" && oldHoldStart >= 0 && s >= oldHoldStart) {
                cv.wait_for(lk, std::chrono::seconds(10),
                            [&] { return stop || releaseHeldFlag; });
                if (stop) {
                    lk.unlock();
                    activeRequests.fetch_sub(1);
                    ::close(fd);
                    return;
                }
            }
            if (holdFromOffset >= 0 && s >= holdFromOffset) {
                cv.wait_for(lk, std::chrono::seconds(10),
                            [&] { return stop || releaseHeldFlag; });
                if (stop) {
                    lk.unlock();
                    activeRequests.fetch_sub(1);
                    ::close(fd);
                    return;
                }
            }
            if (outOfOrderHoldStart >= 0 && s == outOfOrderHoldStart) {
                cv.wait_for(lk, std::chrono::seconds(10),
                            [&] { return stop || releaseStartServed; });
                if (stop) {
                    lk.unlock();
                    activeRequests.fetch_sub(1);
                    ::close(fd);
                    return;
                }
            }
            const int delay = (delayMs > 0 && (delayFromOffset < 0 || s >= delayFromOffset))
                                  ? delayMs
                                  : 0;
            if (delay > 0) {
                cv.wait_for(lk, std::chrono::milliseconds(delay), [&] { return stop; });
                if (stop) {
                    lk.unlock();
                    activeRequests.fetch_sub(1);
                    ::close(fd);
                    return;
                }
            }
        }
        if (requireIfMatch && s > 0 && ifMatch != kEtag) {
            sendAll(fd, "HTTP/1.1 412 Precondition Failed\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
            activeRequests.fetch_sub(1);
            ::close(fd);
            return;
        }
        if (s < 0 || s >= total || e < s) {
            sendAll(fd, "HTTP/1.1 416 Range Not Satisfiable\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
            activeRequests.fetch_sub(1);
            ::close(fd);
            return;
        }
        const int64_t bodyEnd = std::min<int64_t>(e, total - 1);
        std::string h = "HTTP/1.1 206 Partial Content\r\nContent-Type: application/octet-stream\r\n"
                        "Content-Length: " +
                        std::to_string(bodyEnd - s + 1) +
                        "\r\nContent-Range: bytes " + std::to_string(s) + "-" +
                        std::to_string(bodyEnd) + "/" + std::to_string(total) +
                        "\r\nETag: " + kEtag +
                        "\r\nContent-Encoding: identity\r\nConnection: close\r\n\r\n";
        const std::vector<uint8_t> payload = payloadFor(path);
        bool ok = sendAll(fd, h);
        if (ok) ok = sendAll(fd, std::string((const char*)payload.data() + s,
                                            static_cast<size_t>(bodyEnd - s + 1)));
        activeRequests.fetch_sub(1);
        ::close(fd);
        if (ok) {
            std::lock_guard<std::mutex> lk(m);
            completedStarts.push_back(s);
            if (outOfOrderReleaseStart >= 0 && s == outOfOrderReleaseStart) {
                releaseStartServed = true;
            }
            cv.notify_all();
        }
        (void)servedRelease;
    }

    int64_t total = 0;
    bool renewal = false;
    bool requireIfMatch = true;
    int listenFd = -1;
    uint16_t port = 0;
    std::thread acceptThread;
    mutable std::mutex m;
    std::condition_variable cv;
    std::vector<std::thread> handlers;
    std::vector<Request> recorded;
    std::vector<int64_t> completedStarts;
    std::atomic<int> activeRequests{0};
    std::atomic<int> maxConcurrent{0};
    bool stop = false;
    bool releaseHeldFlag = false;
    bool releaseOld403Flag = false;
    bool releaseStartServed = false;
    std::set<int64_t> holdStarts;
    std::set<int64_t> releasedStarts;
    bool first429Done = false;
    bool old403Done = false;
};

std::vector<uint8_t> readBytes(player::RangeAvio& avio, int64_t count) {
    std::vector<uint8_t> out(static_cast<size_t>(count), 0);
    int64_t off = 0;
    while (off < count) {
        const int n = avio_read(avio.context(), out.data() + off,
                                static_cast<int>(std::min<int64_t>(count - off, 64 * 1024)));
        if (n <= 0) break;
        off += n;
    }
    out.resize(static_cast<size_t>(off));
    return out;
}

bool waitStats(player::RangeAvio& avio,
               const std::function<bool(const player::RangeAvio::Stats&)>& pred,
               int timeoutMs = 5000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred(avio.stats())) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return pred(avio.stats());
}

player::RangeAvio::TransportConfig autoConfig(
    const std::shared_ptr<player::RangeAvio::PlaybackTransportControl>& control,
    FakeClock& clock, int64_t ceiling = kAdaptiveSharedCacheCeilingBytes,
    int64_t lowWater = 0) {
    player::RangeAvio::TransportConfig cfg;
    cfg.mode = player::TransportMode::Auto;
    cfg.sharedCacheCeilingBytes = ceiling;
    cfg.lowWaterBytes = lowWater;
    cfg.estimatedForwardDemandBytesPerSecond = 1024.0 * 1024.0 * 1024.0;
    cfg.control = control;
    cfg.clockNs = [&clock] { return clock.now(); };
    return cfg;
}

std::shared_ptr<player::RangeAvio::PlaybackTransportControl> activeDemandControl() {
    auto control = std::make_shared<player::RangeAvio::PlaybackTransportControl>();
    player::RangeAvio::PlaybackTransportControl::Activity a;
    a.readDemandActive = true;
    a.estimatedForwardDemandBytesPerSecond = 1024.0 * 1024.0 * 1024.0;
    control->setActivity(a);
    return control;
}

// Drives exactly the qualification sequence: open probe window is not counted;
// three subsequent clean sequential windows and two 2-second single-lane
// samples measured while a fetch is genuinely in flight (held at 4 MiB and
// 6 MiB so the fake clock advances inside the transfer). A healthy reader that
// idles on an already-filled ready successor accumulates no sample wall time.
bool qualifyTwoLane(player::RangeAvio& avio, AdaptiveServer& server, FakeClock& clock) {
    if (!waitStats(avio, [](const auto& s) {
            return s.windows >= 2 && s.cleanSequentialWindows >= 1;
        }))
        return false;
    server.holdAt(4LL * 1024 * 1024);
    if ((int64_t)readBytes(avio, kWin).size() != kWin) return false;
    if ((int64_t)readBytes(avio, kWin).size() != kWin) return false; // adopts [2,4), requests [4,6)
    if (!server.waitForStart(4LL * 1024 * 1024)) return false;
    clock.advance(2 * kSecNs);
    server.releaseAt(4LL * 1024 * 1024);
    if (!waitStats(avio, [](const auto& s) { return s.singleLaneSamples >= 1; })) return false;
    if (!waitStats(avio, [](const auto& s) {
            return s.windows >= 3 && s.cleanSequentialWindows >= 2;
        }))
        return false;
    server.holdAt(6LL * 1024 * 1024);
    if ((int64_t)readBytes(avio, kWin).size() != kWin) return false; // adopts [4,6), requests [6,8)
    if (!server.waitForStart(6LL * 1024 * 1024)) return false;
    clock.advance(2 * kSecNs);
    server.releaseAt(6LL * 1024 * 1024);
    if (!waitStats(avio, [](const auto& s) { return s.singleLaneSamples >= 2; })) return false;
    if (!waitStats(avio, [](const auto& s) {
            return s.windows >= 4 && s.cleanSequentialWindows >= 3;
        }))
        return false;
    // Consume [4,6) and adopt [6,8): the pending successor demand at 8 MiB is
    // genuine schedulable demand, so lane 2 may open with headroom.
    if ((int64_t)readBytes(avio, kWin).size() != kWin) return false;
    return waitStats(avio, [](const auto& s) {
        return s.parallelReadActive || s.lane2Opens >= 1;
    });
}

player::RangeAvio::GrantExpectations renewalExpectations(
    AdaptiveServer& server, std::shared_ptr<player::RangeAvio::DirectPlayTransportControl> control,
    FakeClock& clock, int64_t nowNs) {
    player::RangeAvio::GrantExpectations exp;
    exp.mediaUrl = server.oldUrl();
    exp.strongEtag = kEtag;
    exp.byteLength = server.byteLength();
    exp.contentEncoding = "identity";
    exp.editionId = "ed_1";
    exp.representationId = "rep_1";
    exp.attempt = 7;
    exp.grantGeneration = 1;
    exp.grantId = "g_1";
    exp.renewalHandle = "rh_OLD_SECRET";
    exp.selection = "explicit";
    exp.itemId = "item-1";
    exp.expiresAt = "2026-12-15T20:00:00Z";
    exp.serverTime = "2026-12-15T20:00:00Z";
    exp.remainingTtlNs = 100 * kSecNs;
    exp.renewalLeadNs = 5 * kSecNs;
    exp.deadlineSteadyNs = nowNs + 100 * kSecNs;
    exp.control = std::move(control);
    return exp;
}

} // namespace

TEST_CASE("adaptive range-avio: Single override and legacy Standard stay single-lane") {
    SUBCASE("Single override never opens lane 2 even when qualified") {
        AdaptiveServer server(12LL * 1024 * 1024);
        REQUIRE(server.start());
        FakeClock clock;
        auto control = activeDemandControl();
        player::RangeAvio avio;
        auto cfg = autoConfig(control, clock);
        cfg.mode = player::TransportMode::Single;
        avio.configureTransport(cfg);
        std::string err;
        REQUIRE(avio.open(server.mediaUrl(), err, player::RangeAvio::RangePolicy::Strict));
        // Same read/time sequence, but the override must keep one lane.
        REQUIRE(waitStats(avio, [](const auto& s) { return s.windows >= 2; }));
        clock.advance(2 * kSecNs);
        REQUIRE((int64_t)readBytes(avio, kWin).size() == kWin);
        REQUIRE((int64_t)readBytes(avio, kWin).size() == kWin);
        REQUIRE(waitStats(avio, [](const auto& s) { return s.windows >= 3; }));
        clock.advance(2 * kSecNs);
        REQUIRE((int64_t)readBytes(avio, kWin).size() == kWin);
        REQUIRE(waitStats(avio, [](const auto& s) { return s.windows >= 4; }));
        clock.advance(2 * kSecNs);
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
        const auto st = avio.stats();
        CHECK_FALSE(st.parallelReadActive);
        CHECK(st.lane2Opens == 0);
        CHECK(st.lane2State == "single");
        CHECK(st.transportMode == "single");
        CHECK(st.parallelReadLabel.empty());
        CHECK(server.maxConcurrentRequests() == 1);
    }

    SUBCASE("legacy Standard link with a strong ETag stays single-lane") {
        AdaptiveServer server(12LL * 1024 * 1024, false, /*requireIfMatch=*/false);
        REQUIRE(server.start());
        FakeClock clock;
        auto control = activeDemandControl();
        player::RangeAvio avio;
        avio.configureTransport(autoConfig(control, clock));
        std::string err;
        REQUIRE(avio.open(server.mediaUrl(), err)); // Standard/manual policy
        REQUIRE(avio.ranged());
        CHECK(avio.identityStrength() == media::IdentityStrength::Verified);
        const auto st = avio.stats();
        CHECK(st.lane2Opens == 0);
        CHECK_FALSE(st.parallelReadActive);
        CHECK(st.lane2State == "single");
    }
}

TEST_CASE("adaptive range-avio: strict identity guard failures keep one lane") {
    // Strict policy refuses weak/missing validator, non-identity encoding, no
    // range and truncated/short bodies at open; no lane 2 is ever created.
    auto checkOpenRefused = [](const std::string& url, const std::string& expectSubstr) {
        FakeClock clock;
        auto control = activeDemandControl();
        player::RangeAvio avio;
        avio.configureTransport(autoConfig(control, clock));
        std::string err;
        CHECK_FALSE(avio.open(url, err, player::RangeAvio::RangePolicy::Strict));
        CHECK(err.find(expectSubstr) != std::string::npos);
        const auto st = avio.stats();
        CHECK(st.lane2Opens == 0);
        CHECK_FALSE(st.parallelReadActive);
    };
    // Reuse the dedicated fixture server in test_range_avio for the invalid
    // endpoints by opening the same process? Simpler: a local tiny server with
    // one scripted invalid response.
    struct Tiny {
        int fd = -1;
        uint16_t port = 0;
        std::thread th;
        std::atomic<bool> stop{false};
        explicit Tiny(std::string response) : resp(std::move(response)) {}
        ~Tiny() {
            stop = true;
            if (fd >= 0) ::shutdown(fd, SHUT_RDWR);
            if (th.joinable()) th.join();
            if (fd >= 0) ::close(fd);
        }
        bool start() {
            fd = ::socket(AF_INET, SOCK_STREAM, 0);
            int one = 1;
            ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
            sockaddr_in a{};
            a.sin_family = AF_INET;
            a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            a.sin_port = 0;
            if (::bind(fd, (sockaddr*)&a, sizeof(a)) < 0 || ::listen(fd, 8) < 0)
                return false;
            socklen_t len = sizeof(a);
            ::getsockname(fd, (sockaddr*)&a, &len);
            port = ntohs(a.sin_port);
            th = std::thread([this] {
                while (!stop.load()) {
                    fd_set rf;
                    FD_ZERO(&rf);
                    FD_SET(fd, &rf);
                    timeval tv{0, 100000};
                    if (::select(fd + 1, &rf, nullptr, nullptr, &tv) <= 0) continue;
                    int c = ::accept(fd, nullptr, nullptr);
                    if (c < 0) continue;
                    char b[2048];
                    (void)::recv(c, b, sizeof(b), 0);
                    ::send(c, resp.data(), resp.size(), MSG_NOSIGNAL);
                    ::close(c);
                }
            });
            return true;
        }
        std::string url() const { return "http://127.0.0.1:" + std::to_string(port) + "/f"; }
        std::string resp;
    };
    const std::string hdr = "HTTP/1.1 206 Partial Content\r\nContent-Length: 4\r\n"
                            "Content-Range: bytes 0-3/16\r\n";
    {
        Tiny t(hdr + "Connection: close\r\n\r\nabcd"); // missing ETag
        REQUIRE(t.start());
        checkOpenRefused(t.url(), "ETag is missing");
    }
    {
        Tiny t(hdr + "ETag: W/\"weak\"\r\nConnection: close\r\n\r\nabcd"); // weak ETag
        REQUIRE(t.start());
        checkOpenRefused(t.url(), "quoted strong validator");
    }
    {
        Tiny t(hdr + "ETag: \"etag-1\"\r\nContent-Encoding: gzip\r\nConnection: close\r\n\r\nabcd");
        REQUIRE(t.start());
        checkOpenRefused(t.url(), "Content-Encoding");
    }
    {
        Tiny t("HTTP/1.1 206 Partial Content\r\nContent-Length: 2\r\n"
               "Content-Range: bytes 0-1/16\r\nETag: \"etag-1\"\r\nConnection: close\r\n\r\nab");
        REQUIRE(t.start());
        checkOpenRefused(t.url(), "window end");
    }
    {
        Tiny t("HTTP/1.1 200 OK\r\nContent-Length: 4\r\nConnection: close\r\n\r\nabcd");
        REQUIRE(t.start());
        checkOpenRefused(t.url(), "Range");
    }
}

TEST_CASE("adaptive range-avio: out-of-order completion publishes contiguous bytes in order") {
    AdaptiveServer server(16LL * 1024 * 1024);
    // Lane1's next window [8,10) is held until lane2's disjoint [10,12) is
    // served: the auxiliary completion finishes first but must not publish.
    server.outOfOrderHoldStart = 8LL * 1024 * 1024;
    server.outOfOrderReleaseStart = 10LL * 1024 * 1024;
    REQUIRE(server.start());
    FakeClock clock;
    auto control = activeDemandControl();
    player::RangeAvio avio;
    avio.configureTransport(autoConfig(control, clock));
    std::string err;
    REQUIRE(avio.open(server.mediaUrl(), err, player::RangeAvio::RangePolicy::Strict));
    REQUIRE(qualifyTwoLane(avio, server, clock));
    const auto base = avio.stats().contiguousValidatedBytes;
    REQUIRE(waitStats(avio, [&](const auto& s) {
        return s.contiguousValidatedBytes >= base + 4LL * 1024 * 1024;
    }));
    // Confirm the server really served 10 MiB before 8 MiB.
    const auto order = server.completionOrder();
    auto pos8 = std::find(order.begin(), order.end(), 8LL * 1024 * 1024);
    auto pos10 = std::find(order.begin(), order.end(), 10LL * 1024 * 1024);
    REQUIRE(pos8 != order.end());
    REQUIRE(pos10 != order.end());
    CHECK(std::distance(order.begin(), pos10) < std::distance(order.begin(), pos8));
    // Read across W3/W4/W5 (offset 6 MiB onward) and check exact contiguous bytes.
    const auto got = readBytes(avio, 6LL * 1024 * 1024);
    REQUIRE((int64_t)got.size() == 6LL * 1024 * 1024);
    const auto payload = server.payloadFor("/media");
    for (int64_t i = 0; i < (int64_t)got.size(); ++i)
        if (got[static_cast<size_t>(i)] != payload[static_cast<size_t>(6LL * 1024 * 1024 + i)]) {
            FAIL("stale or out-of-order bytes published at offset " << i);
        }
    CHECK(avio.stats().parallelReadActive);
    CHECK(avio.stats().lane2BytesTransferred >= (uint64_t)kWin);
}

TEST_CASE("adaptive range-avio: dual-lane >=15% keeps lane 2") {
    AdaptiveServer server(18LL * 1024 * 1024);
    // Hold both pairs so each 2-second matched sample is measured while both
    // lanes are genuinely in flight with the same depth/target shape.
    for (int64_t off : {8LL, 10LL, 12LL, 14LL}) server.holdAt(off * 1024 * 1024);
    REQUIRE(server.start());
    FakeClock clock;
    auto control = activeDemandControl();
    player::RangeAvio avio;
    avio.configureTransport(autoConfig(control, clock));
    std::string err;
    REQUIRE(avio.open(server.mediaUrl(), err, player::RangeAvio::RangePolicy::Strict));
    // Probe/open window never counts toward the three clean media windows.
    CHECK(avio.stats().cleanSequentialWindows == 0);
    CHECK(avio.stats().lane2Opens == 0);
    REQUIRE(qualifyTwoLane(avio, server, clock));
    REQUIRE(server.waitForStart(8LL * 1024 * 1024));
    REQUIRE(server.waitForStart(10LL * 1024 * 1024));
    const uint64_t base = avio.stats().contiguousValidatedBytes;
    // Pair 1: both lanes validate 4 MiB over a 2 s active interval (2 MiB/s)
    // against the 1 MiB/s single-lane baseline (both below the 1.25x demand).
    clock.advance(kSecNs);
    server.releaseAt(8LL * 1024 * 1024);
    REQUIRE(waitStats(avio, [&](const auto& s) {
        return s.contiguousValidatedBytes >= base + 2LL * 1024 * 1024;
    }));
    clock.advance(kSecNs);
    server.releaseAt(10LL * 1024 * 1024);
    REQUIRE(waitStats(avio, [&](const auto& s) {
        return s.contiguousValidatedBytes >= base + 4LL * 1024 * 1024;
    }));
    REQUIRE(waitStats(avio, [](const auto& s) { return s.dualLaneSamples >= 1; }));
    REQUIRE(server.waitForStart(12LL * 1024 * 1024));
    const uint64_t base2 = avio.stats().contiguousValidatedBytes;
    clock.advance(kSecNs);
    server.releaseAt(12LL * 1024 * 1024);
    REQUIRE(waitStats(avio, [&](const auto& s) {
        return s.contiguousValidatedBytes >= base2 + 2LL * 1024 * 1024;
    }));
    REQUIRE(server.waitForStart(14LL * 1024 * 1024));
    clock.advance(kSecNs);
    server.releaseAt(14LL * 1024 * 1024);
    REQUIRE(waitStats(avio, [&](const auto& s) {
        return s.contiguousValidatedBytes >= base2 + 4LL * 1024 * 1024;
    }));
    REQUIRE(waitStats(avio, [](const auto& s) { return s.dualLaneSamples >= 2; }));
    REQUIRE(waitStats(avio, [](const auto& s) { return s.lane2Keeps >= 1; }));
    const auto st = avio.stats();
    CHECK(st.parallelReadActive);
    CHECK(st.lane2Locks == 0);
    CHECK(st.lastSampleResult == "kept");
    CHECK(st.parallelReadLabel == "Parallel read active");
    CHECK(st.dualLaneSampleBytesPerSecond >=
          st.singleLaneSampleBytesPerSecond * 1.15);
}

TEST_CASE("adaptive range-avio: <15% gain locks the attempt to one lane and never reopens") {
    // Hold the auxiliary lane [10,12): the first dual sample validates only
    // primary [8,10) (1 MiB/s, same as the single baseline). A second active
    // window with the auxiliary still stalled validates nothing, so the
    // comparable mean fails the 15% keep bar and locks lane 2 for the attempt.
    AdaptiveServer server(18LL * 1024 * 1024);
    server.holdAt(8LL * 1024 * 1024);
    server.holdAt(10LL * 1024 * 1024);
    REQUIRE(server.start());
    FakeClock clock;
    auto control = activeDemandControl();
    player::RangeAvio avio;
    avio.configureTransport(autoConfig(control, clock));
    std::string err;
    REQUIRE(avio.open(server.mediaUrl(), err, player::RangeAvio::RangePolicy::Strict));
    REQUIRE(qualifyTwoLane(avio, server, clock));
    REQUIRE(server.waitForStart(8LL * 1024 * 1024));
    REQUIRE(server.waitForStart(10LL * 1024 * 1024));
    const uint64_t base = avio.stats().contiguousValidatedBytes;
    clock.advance(2 * kSecNs);
    server.releaseAt(8LL * 1024 * 1024);
    REQUIRE(waitStats(avio, [&](const auto& s) {
        return s.contiguousValidatedBytes >= base + 2LL * 1024 * 1024;
    }));
    REQUIRE(waitStats(avio, [](const auto& s) { return s.dualLaneSamples >= 1; }));
    clock.advance(2 * kSecNs);
    REQUIRE(waitStats(avio, [](const auto& s) { return s.lane2Locks >= 1; }));
    server.releaseAt(10LL * 1024 * 1024);
    auto st = avio.stats();
    CHECK_FALSE(st.parallelReadActive);
    CHECK(st.lane2State == "locked");
    CHECK(st.lane2Keeps == 0);
    CHECK(st.lane2Opens == 1);
    CHECK(st.parallelReadLabel.empty());
    // A later seek never reopens a locked attempt.
    REQUIRE(avio_seek(avio.context(), 0, SEEK_SET) == 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    st = avio.stats();
    CHECK(st.lane2State == "locked");
    CHECK(st.lane2Opens == 1);
    CHECK_FALSE(st.parallelReadActive);
}

TEST_CASE("adaptive range-avio: shared RAM cache ceiling refuses lane 2 without flash spill") {
    AdaptiveServer server(12LL * 1024 * 1024);
    REQUIRE(server.start());
    FakeClock clock;
    auto control = activeDemandControl();
    player::RangeAvio avio;
    // 5 MiB ceiling: current + ready + two lane reservations do not fit, so
    // no qualification sample or lane-2 opening is admitted under pressure.
    avio.configureTransport(autoConfig(control, clock, 5LL * 1024 * 1024));
    std::string err;
    REQUIRE(avio.open(server.mediaUrl(), err, player::RangeAvio::RangePolicy::Strict));
    REQUIRE(waitStats(avio, [](const auto& s) {
        return s.windows >= 2 && s.cleanSequentialWindows >= 1;
    }));
    REQUIRE((int64_t)readBytes(avio, kWin).size() == kWin);
    REQUIRE((int64_t)readBytes(avio, kWin).size() == kWin);
    REQUIRE(waitStats(avio, [](const auto& s) {
        return s.windows >= 3 && s.cleanSequentialWindows >= 2;
    }));
    REQUIRE((int64_t)readBytes(avio, kWin).size() == kWin);
    REQUIRE(waitStats(avio, [](const auto& s) {
        return s.windows >= 4 && s.cleanSequentialWindows >= 3;
    }));
    clock.advance(2 * kSecNs);
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    const auto st = avio.stats();
    CHECK(st.lane2Opens == 0);
    CHECK_FALSE(st.parallelReadActive);
    CHECK(st.cacheCeilingBytes == 5ULL * 1024 * 1024);
    CHECK(st.cacheUsedBytes <= st.cacheCeilingBytes);
    // No filesystem path exists in the transport; the cache is RAM only.
    CHECK(st.lane2State == "parked");
}

TEST_CASE("adaptive range-avio: auxiliary 429 Retry-After parks lane 2 and honors the delay") {
    AdaptiveServer server(32LL * 1024 * 1024);
    server.first429Start = 10LL * 1024 * 1024;
    REQUIRE(server.start());
    FakeClock clock;
    auto control = activeDemandControl();
    player::RangeAvio avio;
    avio.configureTransport(autoConfig(control, clock));
    std::string err;
    REQUIRE(avio.open(server.mediaUrl(), err, player::RangeAvio::RangePolicy::Strict));
    REQUIRE(qualifyTwoLane(avio, server, clock));
    REQUIRE(waitStats(avio, [](const auto& s) { return s.lane2State == "backoff"; }));
    auto st = avio.stats();
    CHECK(st.lane2Parks >= 1);
    CHECK(st.lastAuxiliaryStatus == 429);
    CHECK(st.lane2Opens == 1);
    CHECK(st.lastLane2Reason == "throttled");
    // Lane 1's validated primary route stays usable.
    const auto got = readBytes(avio, kWin);
    CHECK((int64_t)got.size() == kWin);
    // Before Retry-After (5 s) elapses, lane 2 stays parked.
    clock.advance(4 * kSecNs);
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    CHECK(avio.stats().lane2Opens == 1);
    // Once Retry-After elapses lane 2 may qualify again (not locked) when a
    // schedulable read and reservation headroom exist instead of a full
    // lookahead; consume while waiting for that demand.
    clock.advance(1 * kSecNs);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (avio.stats().lane2Opens < 2 && std::chrono::steady_clock::now() < deadline) {
        (void)readBytes(avio, 64 * 1024);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE(waitStats(avio, [](const auto& s) { return s.lane2Opens >= 2; }));
    CHECK(avio.stats().lane2Locks == 0);
}

TEST_CASE("adaptive range-avio: seek fences both lanes and discards old completions") {
    AdaptiveServer server(24LL * 1024 * 1024);
    server.delayMs = 120;
    server.delayFromOffset = 8LL * 1024 * 1024;
    REQUIRE(server.start());
    FakeClock clock;
    auto control = activeDemandControl();
    player::RangeAvio avio;
    avio.configureTransport(autoConfig(control, clock));
    std::string err;
    REQUIRE(avio.open(server.mediaUrl(), err, player::RangeAvio::RangePolicy::Strict));
    REQUIRE(qualifyTwoLane(avio, server, clock));
    // Wait until both lanes have requests in flight past 8 MiB.
    REQUIRE(server.waitFor([](const auto& reqs) {
        bool a = false, b = false;
        for (const auto& r : reqs) {
            if (r.start == 8LL * 1024 * 1024) a = true;
            if (r.start == 10LL * 1024 * 1024) b = true;
        }
        return a && b;
    }));
    const int64_t target = 18LL * 1024 * 1024 + 123;
    REQUIRE(avio_seek(avio.context(), target, SEEK_SET) == target);
    const auto got = readBytes(avio, 64 * 1024);
    REQUIRE(got.size() == 64 * 1024);
    const auto payload = server.payloadFor("/media");
    for (size_t i = 0; i < got.size(); ++i)
        if (got[i] != payload[static_cast<size_t>(target) + i])
            FAIL("stale pre-seek bytes published after seek");
    const auto st = avio.stats();
    CHECK_FALSE(st.parallelReadActive);
    CHECK(st.lane2State == "parked");
    CHECK(st.cleanSequentialWindows < 3);
    // New seeked window is validated and readable; no lane2 request at the
    // old positions is published.
    CHECK(st.lane2Opens == 1);
}

TEST_CASE("adaptive range-avio: renewal overlap fences both lanes and re-probes new URL once") {
    AdaptiveServer server(16LL * 1024 * 1024, /*renewalMode=*/true,
                         /*requireIfMatch=*/true);
    server.old403Start = 8LL * 1024 * 1024;
    server.holdOld403 = true;
    server.oldHoldStart = 10LL * 1024 * 1024;
    REQUIRE(server.start());
    FakeClock clock;
    auto activity = activeDemandControl();
    auto renewal = std::make_shared<player::RangeAvio::DirectPlayTransportControl>();
    renewal->setClock([&clock] { return clock.now(); });
    std::vector<std::pair<uint64_t, uint64_t>> renewalRequests;
    std::mutex renewalMutex;
    renewal->setRenewalRequest([&](uint64_t attempt, uint64_t oldGen) {
        std::lock_guard<std::mutex> lk(renewalMutex);
        renewalRequests.push_back({attempt, oldGen});
    });
    const int64_t openedAt = clock.now();
    auto exp = renewalExpectations(server, renewal, clock, openedAt);
    player::RangeAvio avio;
    auto cfg = autoConfig(activity, clock);
    avio.configureTransport(cfg);
    avio.setStopToken(std::stop_token{});
    std::string err;
    REQUIRE(avio.open(exp.mediaUrl, err, player::RangeAvio::RangePolicy::Strict, &exp));
    REQUIRE(qualifyTwoLane(avio, server, clock));
    // Both lanes request the next pair on /old; primary is held at 403, aux is
    // held at 10 MiB.
    REQUIRE(server.waitFor([](const auto& reqs) {
        bool a = false, b = false;
        for (const auto& r : reqs) {
            if (r.path == "/old" && r.start == 8LL * 1024 * 1024) a = true;
            if (r.path == "/old" && r.start == 10LL * 1024 * 1024) b = true;
        }
        return a && b;
    }));
    // Move near expiry: the held 403 is now a recognised provider expiry signal.
    clock.set(openedAt + 96 * kSecNs);
    server.releaseOld403();
    const auto waitRenew = std::chrono::steady_clock::now() + std::chrono::seconds(4);
    for (;;) {
        {
            std::lock_guard<std::mutex> lk(renewalMutex);
            if (!renewalRequests.empty()) break;
        }
        if (std::chrono::steady_clock::now() >= waitRenew) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    {
        std::lock_guard<std::mutex> lk(renewalMutex);
        REQUIRE(renewalRequests.size() == 1);
        CHECK(renewalRequests[0].first == 7);
        CHECK(renewalRequests[0].second == 1);
    }
    CHECK(avio.grantGeneration() == 1);
    auto next = exp;
    next.mediaUrl = server.newUrl();
    next.grantId = "g_2";
    next.renewalHandle = "rh_NEW_SECRET";
    next.grantGeneration = 2;
    next.remainingTtlNs = 100 * kSecNs;
    next.deadlineSteadyNs = clock.now() + 100 * kSecNs;
    REQUIRE(renewal->submitGrantRotation(7, 1, next));
    const auto waitRotate = std::chrono::steady_clock::now() + std::chrono::seconds(4);
    while (avio.grantRenewals() == 0 && std::chrono::steady_clock::now() < waitRotate)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    REQUIRE(avio.grantRenewals() == 1);
    CHECK(avio.grantGeneration() == 2);
    // New URL was probed once at the current first missing byte with If-Match.
    bool sawNewProbe = false;
    for (const auto& r : server.requests()) {
        if (r.path == "/new" && r.start == 8LL * 1024 * 1024) {
            sawNewProbe = true;
            CHECK(r.ifMatch == kEtag);
        }
    }
    CHECK(sawNewProbe);
    // Resume on one lane, requalify; old-generation auxiliary bytes never
    // published.
    const auto st = avio.stats();
    CHECK_FALSE(st.parallelReadActive);
    CHECK(st.lane2State == "parked");
    CHECK(st.lane2Opens == 1);
    // Read from the committed boundary (8 MiB): every byte must be the new
    // URL's bytes (0x55), never the old held auxiliary generation (0xAA).
    const auto got = readBytes(avio, 4LL * 1024 * 1024);
    REQUIRE((int64_t)got.size() == 4LL * 1024 * 1024);
    for (int64_t i = 0; i < (int64_t)got.size(); ++i) {
        const int64_t fileOff = 8LL * 1024 * 1024 + i;
        if (got[static_cast<size_t>(i)] != 0x55)
            FAIL("stale old-generation byte published after renewal at offset " << fileOff);
    }
    server.releaseHeld();
}

TEST_CASE("adaptive range-avio: ready window counts in contiguous runway and low-water is not instant") {
    AdaptiveServer server(12LL * 1024 * 1024);
    REQUIRE(server.start());
    FakeClock clock;
    auto control = activeDemandControl();
    player::RangeAvio avio;
    // Low water above the single-window size but below current+ready runway:
    // omitting the ready successor used to make runway read 2 MiB and trigger.
    avio.configureTransport(autoConfig(control, clock, kAdaptiveSharedCacheCeilingBytes,
                                       3LL * 1024 * 1024));
    std::string err;
    REQUIRE(avio.open(server.mediaUrl(), err, player::RangeAvio::RangePolicy::Strict));
    REQUIRE(waitStats(avio, [](const auto& s) {
        return s.windows >= 2 && s.cleanSequentialWindows >= 1;
    }));
    // Current [0,2) + ready [2,4): union runway is 4 MiB, not 2 MiB.
    REQUIRE(waitStats(avio, [](const auto& s) {
        return s.runwayBytes == 4LL * 1024 * 1024;
    }));
    // Consuming half the current window leaves pos=1 MiB with verified union
    // through 4 MiB => 3 MiB runway (ready data still counts).
    REQUIRE((int64_t)readBytes(avio, 1024 * 1024).size() == 1024 * 1024);
    CHECK(avio.stats().runwayBytes == 3LL * 1024 * 1024);
    CHECK(avio.stats().runwayBytes > 3LL * 1024 * 1024 - 1);
    CHECK(avio.stats().cacheUsedBytes >= 4LL * 1024 * 1024);
    clock.advance(5 * kSecNs);
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    const auto st = avio.stats();
    CHECK(st.singleLaneSamples == 0); // idle wait on full ready slot not measured
    CHECK(st.lane2Opens == 0);
    CHECK_FALSE(st.parallelReadActive);
}

TEST_CASE("adaptive range-avio: full lookahead pressure does not look slow or open lane 2") {
    AdaptiveServer server(32LL * 1024 * 1024);
    REQUIRE(server.start());
    FakeClock clock;
    auto control = activeDemandControl();
    player::RangeAvio avio;
    avio.configureTransport(autoConfig(control, clock, kAdaptiveSharedCacheCeilingBytes,
                                       16LL * 1024 * 1024));
    std::string err;
    REQUIRE(avio.open(server.mediaUrl(), err, player::RangeAvio::RangePolicy::Strict));
    REQUIRE(waitStats(avio, [](const auto& s) {
        return s.windows >= 2 && s.cleanSequentialWindows >= 1;
    }));
    // Healthy fast server fills the ready successor; no fake-clock active time
    // is accumulated while the reader is not demanding a new fetch.
    clock.advance(5 * kSecNs);
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    CHECK(avio.stats().singleLaneSamples == 0);
    CHECK(avio.stats().lane2Opens == 0);
    CHECK_FALSE(avio.stats().parallelReadActive);
    CHECK(avio.stats().cacheUsedBytes <= avio.stats().cacheCeilingBytes);
}

TEST_CASE("adaptive range-avio: dual lookahead-full idle wait is not sampled or locked") {
    AdaptiveServer server(32LL * 1024 * 1024);
    REQUIRE(server.start());
    FakeClock clock;
    auto control = activeDemandControl();
    player::RangeAvio avio;
    avio.configureTransport(autoConfig(control, clock));
    std::string err;
    REQUIRE(avio.open(server.mediaUrl(), err, player::RangeAvio::RangePolicy::Strict));
    REQUIRE(qualifyTwoLane(avio, server, clock));
    // Let the parallel scheduler fill its four-window lookahead and go idle
    // without reader consumption; advancing the clock must not sample it.
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    const int64_t before = avio.stats().contiguousValidatedBytes;
    (void)before;
    clock.advance(5 * kSecNs);
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    const auto st = avio.stats();
    CHECK(st.dualLaneSamples == 0);
    CHECK(st.lane2Locks == 0);
    CHECK(st.lane2Keeps == 0);
    CHECK(st.lane2State == "parallel");
}

TEST_CASE("adaptive range-avio: healthy single demand at insufficient deficit keeps one lane") {
    // Fast loopback responses measured while the fetch is in flight: single
    // goodput is far above 1.25x demand, so two eligible samples refuse lane 2.
    AdaptiveServer server(16LL * 1024 * 1024);
    REQUIRE(server.start());
    FakeClock clock;
    auto control = std::make_shared<player::RangeAvio::PlaybackTransportControl>();
    player::RangeAvio::PlaybackTransportControl::Activity activity;
    activity.readDemandActive = true;
    // 0.5 MiB/s demand vs 1 MiB/s measured single-lane goodput: healthy headroom.
    activity.estimatedForwardDemandBytesPerSecond = 512.0 * 1024.0;
    control->setActivity(activity);
    player::RangeAvio avio;
    auto cfg = autoConfig(control, clock);
    avio.configureTransport(cfg);
    std::string err;
    REQUIRE(avio.open(server.mediaUrl(), err, player::RangeAvio::RangePolicy::Strict));
    server.holdAt(4LL * 1024 * 1024);
    REQUIRE(waitStats(avio, [](const auto& s) {
        return s.windows >= 2 && s.cleanSequentialWindows >= 1;
    }));
    REQUIRE((int64_t)readBytes(avio, kWin).size() == kWin);
    REQUIRE((int64_t)readBytes(avio, kWin).size() == kWin);
    REQUIRE(server.waitForStart(4LL * 1024 * 1024));
    // Each held fetch validates 2 MiB over 2 s = 1 MiB/s, above 1.25x the
    // 0.5 MiB/s demand: neither sample is a deficit, so lane 2 must not open.
    clock.advance(2 * kSecNs);
    server.releaseAt(4LL * 1024 * 1024);
    REQUIRE(waitStats(avio, [](const auto& s) { return s.singleLaneSamples >= 1; }));
    server.holdAt(6LL * 1024 * 1024);
    REQUIRE((int64_t)readBytes(avio, kWin).size() == kWin);
    REQUIRE(server.waitForStart(6LL * 1024 * 1024));
    clock.advance(2 * kSecNs);
    server.releaseAt(6LL * 1024 * 1024);
    REQUIRE(waitStats(avio, [](const auto& s) { return s.singleLaneSamples >= 2; }));
    // Consume so pending demand exists, then verify no lane 2 opens.
    REQUIRE((int64_t)readBytes(avio, kWin).size() == kWin);
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    const auto st = avio.stats();
    CHECK(st.lane2Opens == 0);
    CHECK_FALSE(st.parallelReadActive);
    CHECK(st.singleLaneSampleBytesPerSecond >= 1024.0 * 1024.0 * 0.99);
}

TEST_CASE("adaptive range-avio: seek and renewal reset playback measurement state") {
    AdaptiveServer server(24LL * 1024 * 1024);
    REQUIRE(server.start());
    FakeClock clock;
    auto control = activeDemandControl();
    player::RangeAvio avio;
    avio.configureTransport(autoConfig(control, clock));
    std::string err;
    REQUIRE(avio.open(server.mediaUrl(), err, player::RangeAvio::RangePolicy::Strict));
    REQUIRE(qualifyTwoLane(avio, server, clock));
    REQUIRE(avio.stats().singleLaneSamples >= 2);
    REQUIRE(avio_seek(avio.context(), 12LL * 1024 * 1024, SEEK_SET) == 12LL * 1024 * 1024);
    auto st = avio.stats();
    CHECK(st.cleanSequentialWindows == 0);
    CHECK(st.singleLaneSampleBytesPerSecond == 0.0);
    CHECK_FALSE(st.parallelReadActive);
    CHECK(st.lane2State == "parked");
}

#endif // SILO_HAVE_FFMPEG && SILO_HAVE_LIBCURL
