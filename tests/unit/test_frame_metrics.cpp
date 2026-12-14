#include <doctest.h>

#include <cstdint>
#include <string>
#include <vector>

#include <httplib/httplib.h>
#include <nlohmann/json.hpp>

#include "alloc_counter.hpp"
#include "platform/debug_server.hpp"
#include "platform/diagnostics.hpp"
#include "platform/frame_metrics.hpp"

namespace {

using nlohmann::json;
using platform::EventCode;
using platform::EventRecord;
using platform::FrameBudgetSnapshot;
using platform::FrameMetrics;
using platform::FramePhaseMetric;
using platform::FrameSample;
using platform::FrameScene;

FrameSample sampleFor(FrameScene scene, std::uint64_t frame) {
    FrameSample sample;
    sample.scene = scene;
    sample.frame = frame;
    return sample;
}

void addMs(FrameSample& sample, FramePhaseMetric metric, std::uint64_t ms) {
    platform::frameSampleAddPhase(sample, metric, ms * 1'000'000ULL);
}

const platform::FrameDistribution& phase(const FrameBudgetSnapshot& snapshot, FrameScene scene,
                                         FramePhaseMetric metric) {
    return snapshot.whole[static_cast<std::size_t>(scene)]
        .phases[static_cast<std::size_t>(metric)];
}

} // namespace

TEST_CASE("frame metrics histogram accumulates exact buckets and moments") {
    platform::FrameHistogram histogram;
    histogram.addDuration(250'000);
    histogram.addDuration(500'000);
    histogram.addDuration(1'000'000);
    histogram.addDuration(16'600'000);
    histogram.addDuration(2'000'000'000); // past the last edge: open-ended bucket

    CHECK(histogram.count == 5);
    CHECK(histogram.sum == 250'000ULL + 500'000ULL + 1'000'000ULL + 16'600'000ULL +
                               2'000'000'000ULL);
    CHECK(histogram.min == 250'000);
    CHECK(histogram.max == 2'000'000'000);
    CHECK(histogram.mean() == histogram.sum / 5);
    CHECK(histogram.buckets[0] == 0);
    CHECK(histogram.buckets[1] == 1);  // 250 us
    CHECK(histogram.buckets[2] == 1);  // 500 us
    CHECK(histogram.buckets[4] == 1);  // 1 ms
    CHECK(histogram.buckets[17] == 1); // 16.6 ms
    CHECK(histogram.buckets[26] == 1); // 1 s+ (open-ended)
    std::uint64_t bucketTotal = 0;
    for (std::uint32_t count : histogram.buckets) bucketTotal += count;
    CHECK(bucketTotal == histogram.count);

    const platform::FrameDistribution distribution = histogram.distribution();
    CHECK(distribution.sampled);
    CHECK(distribution.count == histogram.count);
    CHECK(distribution.min == histogram.min);
    CHECK(distribution.max == histogram.max);
    CHECK(distribution.mean == histogram.mean());

    // The same accumulation through a recorded frame lands in its scene only.
    FrameMetrics metrics;
    metrics.startRun("bucket-run", 0);
    FrameSample sample = sampleFor(FrameScene::EmptyHome, 1);
    addMs(sample, FramePhaseMetric::Render, 5);
    metrics.record(sample);
    const FrameBudgetSnapshot snapshot = metrics.snapshot();
    const auto& render = phase(snapshot, FrameScene::EmptyHome, FramePhaseMetric::Render);
    REQUIRE(render.sampled);
    CHECK(render.count == 1);
    CHECK(render.min == 5'000'000);
    CHECK(render.max == 5'000'000);
    CHECK(render.mean == 5'000'000);
    CHECK(snapshot.whole[static_cast<std::size_t>(FrameScene::EmptyHome)].frames == 1);
}

TEST_CASE("frame metrics percentiles match hand-computed values") {
    FrameMetrics metrics;
    metrics.startRun("percentile-run", 0);
    // 100 samples: 50 x 1 ms, 30 x 10 ms, 15 x 20 ms, 5 x 50 ms.
    // p50 rank 50 -> 1 ms, p95 rank 95 -> 20 ms, p99 rank 99 -> 50 ms.
    for (int i = 0; i < 100; ++i) {
        FrameSample sample = sampleFor(FrameScene::Hud, static_cast<std::uint64_t>(i + 1));
        const std::uint64_t ms =
            i < 50 ? 1 : (i < 80 ? 10 : (i < 95 ? 20 : 50));
        addMs(sample, FramePhaseMetric::FrameInterval, ms);
        metrics.record(sample);
    }
    const FrameBudgetSnapshot snapshot = metrics.snapshot();
    const auto& interval =
        phase(snapshot, FrameScene::Hud, FramePhaseMetric::FrameInterval);
    REQUIRE(interval.sampled);
    CHECK(interval.count == 100);
    CHECK(interval.min == 1'000'000);
    CHECK(interval.max == 50'000'000);
    CHECK(interval.mean == 9'000'000); // (50 + 300 + 300 + 250) / 100 ms
    CHECK(interval.p50 == 1'000'000);
    CHECK(interval.p95 == 20'000'000);
    CHECK(interval.p99 == 50'000'000);
    CHECK(interval.overBudget == 20); // 15 x 20 ms + 5 x 50 ms
    CHECK(snapshot.whole[static_cast<std::size_t>(FrameScene::Hud)].overBudgetFrames == 20);
}

TEST_CASE("frame metrics over-budget count uses the 16.6 ms budget") {
    platform::FrameHistogram histogram;
    histogram.addDuration(16'599'999);
    histogram.addDuration(16'600'000); // exactly at budget: not over
    histogram.addDuration(16'600'001);
    histogram.addDuration(20'000'000);
    CHECK(histogram.count == 4);
    CHECK(histogram.overBudget == 2);

    FrameMetrics metrics;
    metrics.startRun("budget-run", 0);
    FrameSample atBudget = sampleFor(FrameScene::EmptyHome, 1);
    addMs(atBudget, FramePhaseMetric::FrameInterval, 16);
    platform::frameSampleAddPhase(atBudget, FramePhaseMetric::FrameInterval, 600'000);
    metrics.record(atBudget);
    FrameSample overBudget = sampleFor(FrameScene::EmptyHome, 2);
    addMs(overBudget, FramePhaseMetric::FrameInterval, 16);
    platform::frameSampleAddPhase(overBudget, FramePhaseMetric::FrameInterval, 600'001);
    metrics.record(overBudget);
    // A non-interval phase over the budget counts in its own histogram but
    // does not mark the frame interval over-budget.
    FrameSample slowRender = sampleFor(FrameScene::EmptyHome, 3);
    addMs(slowRender, FramePhaseMetric::Render, 25);
    metrics.record(slowRender);

    const FrameBudgetSnapshot snapshot = metrics.snapshot();
    const auto sceneIndex = static_cast<std::size_t>(FrameScene::EmptyHome);
    CHECK(snapshot.whole[sceneIndex].overBudgetFrames == 1);
    CHECK(phase(snapshot, FrameScene::EmptyHome, FramePhaseMetric::FrameInterval).overBudget == 1);
    CHECK(phase(snapshot, FrameScene::EmptyHome, FramePhaseMetric::Render).overBudget == 1);
}

TEST_CASE("frame metrics ring drops the oldest sample and counts the drop") {
    FrameMetrics metrics;
    metrics.startRun("ring-run", 0);
    FrameSample oldest = sampleFor(FrameScene::Rail, 1);
    addMs(oldest, FramePhaseMetric::Render, 1);
    metrics.record(oldest);
    for (std::uint64_t frame = 2; frame <= 121; ++frame) {
        FrameSample sample = sampleFor(FrameScene::FilmHudHidden, frame);
        addMs(sample, FramePhaseMetric::Render, 1);
        metrics.record(sample);
    }
    const FrameBudgetSnapshot snapshot = metrics.snapshot();
    CHECK(snapshot.frames == 121);
    CHECK(snapshot.droppedSamples == 1);
    CHECK(snapshot.rollingSamples == platform::kFrameRollingWindow);
    CHECK(snapshot.rollingStartFrame == 2);
    CHECK(snapshot.rollingEndFrame == 121);
    // Whole-window summary kept the evicted sample; the rolling window did not.
    const auto rail = static_cast<std::size_t>(FrameScene::Rail);
    const auto film = static_cast<std::size_t>(FrameScene::FilmHudHidden);
    CHECK(snapshot.whole[rail].frames == 1);
    CHECK(snapshot.whole[rail].droppedSamples == 1);
    CHECK(snapshot.whole[film].frames == 120);
    CHECK(snapshot.whole[film].droppedSamples == 0);
    CHECK(snapshot.rolling[rail].frames == 0);
    CHECK(snapshot.rolling[film].frames == 120);
}

TEST_CASE("frame metrics keep separate summaries per scene") {
    FrameMetrics metrics;
    metrics.startRun("scene-run", 0);
    FrameSample home = sampleFor(FrameScene::EmptyHome, 1);
    addMs(home, FramePhaseMetric::Render, 5);
    metrics.record(home);
    FrameSample hudA = sampleFor(FrameScene::Hud, 2);
    addMs(hudA, FramePhaseMetric::Render, 9);
    metrics.record(hudA);
    FrameSample hudB = sampleFor(FrameScene::Hud, 3);
    addMs(hudB, FramePhaseMetric::Render, 7);
    metrics.record(hudB);

    const FrameBudgetSnapshot snapshot = metrics.snapshot();
    CHECK(snapshot.whole[static_cast<std::size_t>(FrameScene::EmptyHome)].frames == 1);
    CHECK(snapshot.whole[static_cast<std::size_t>(FrameScene::Hud)].frames == 2);
    CHECK(snapshot.whole[static_cast<std::size_t>(FrameScene::Rail)].frames == 0);
    CHECK(phase(snapshot, FrameScene::EmptyHome, FramePhaseMetric::Render).mean == 5'000'000);
    CHECK(phase(snapshot, FrameScene::Hud, FramePhaseMetric::Render).mean == 8'000'000);
    CHECK_FALSE(phase(snapshot, FrameScene::EmptyHome, FramePhaseMetric::Swap).sampled);
    CHECK_FALSE(phase(snapshot, FrameScene::Hud, FramePhaseMetric::Swap).sampled);

    const json body = json::parse(platform::frameBudgetJson(snapshot, 30));
    CHECK(body["window"]["scenes"].contains("empty-home"));
    CHECK(body["window"]["scenes"].contains("hud"));
    CHECK_FALSE(body["window"]["scenes"].contains("rail"));
    CHECK(body["window"]["scenes"]["empty-home"]["metrics"]["render"]["meanMs"] ==
          doctest::Approx(5.0));
    CHECK(body["window"]["scenes"]["hud"]["metrics"]["render"]["meanMs"] == doctest::Approx(8.0));
    CHECK(body["window"]["scenes"]["empty-home"]["metrics"]["swap"].is_null());
    CHECK(body["rolling"]["samples"] == 3);
}

TEST_CASE("frame metrics report null for a metric that was never sampled") {
    FrameMetrics metrics;
    metrics.startRun("null-run", 0);
    FrameSample sample = sampleFor(FrameScene::EmptyHome, 1);
    addMs(sample, FramePhaseMetric::FrameInterval, 10);
    metrics.record(sample);

    const FrameBudgetSnapshot snapshot = metrics.snapshot();
    const json body = json::parse(platform::frameBudgetJson(snapshot, 30));
    const json& scene = body["window"]["scenes"]["empty-home"];
    CHECK(scene["metrics"]["frameInterval"].is_object());
    CHECK(scene["metrics"]["render"].is_null());
    CHECK(scene["metrics"]["capture"].is_null());
    CHECK(scene["allocations"]["bytes"].is_null());
    CHECK(scene["allocations"]["operations"].is_null());
    CHECK(scene["uploads"]["bytes"].is_null());
    CHECK(scene["uploads"]["operations"].is_null());
    CHECK(scene["draw"]["rectangles"].is_null());
    CHECK(scene["draw"]["glyphs"].is_null());
    CHECK(scene["overBudgetFrames"] == 0);
    CHECK_FALSE(body["window"]["scenes"].contains("hud"));

    const json player = json::parse(platform::frameBudgetPlayerJson(snapshot));
    CHECK(player["scenes"]["empty-home"]["metrics"]["render"].is_null());
    CHECK(player["run"] == "null-run");
    CHECK(player["startFrame"] == 1);
    CHECK(player["endFrame"] == 1);

    // A sampled zero (an allocation counter observed 0) is an object with 0,
    // never confused with the null "not sampled" above.
    FrameSample zeroAllocations = sampleFor(FrameScene::Rail, 2);
    zeroAllocations.hasAllocations = true;
    zeroAllocations.allocatedBytes = 0;
    zeroAllocations.allocationOps = 0;
    metrics.record(zeroAllocations);
    const json observed = json::parse(platform::frameBudgetJson(metrics.snapshot(), 30));
    const json& allocations = observed["window"]["scenes"]["rail"]["allocations"];
    REQUIRE(allocations["bytes"].is_object());
    CHECK(allocations["bytes"]["mean"] == 0);
    CHECK(allocations["operations"]["mean"] == 0);
    CHECK(observed["window"]["scenes"]["rail"]["uploads"]["bytes"].is_null());
}

TEST_CASE("frame metrics record path allocates nothing") {
    FrameMetrics metrics;
    metrics.startRun("alloc-run", 0);
    FrameSample sample = sampleFor(FrameScene::EmptyHome, 1);
    addMs(sample, FramePhaseMetric::Render, 1);
    metrics.record(sample); // warm up any lazy state

    const std::size_t before = testsupport::testAllocationCount();
    for (int i = 0; i < 1000; ++i) {
        sample.frame = static_cast<std::uint64_t>(i + 2);
        metrics.record(sample);
    }
    CHECK(testsupport::testAllocationCount() == before);
}

TEST_CASE("frame metrics publish a summary event and serve a run-keyed result") {
    debugapi::Config cfg;
    cfg.enabled = true;
    cfg.token = "t";
    cfg.port = 0;
    debugapi::Server srv;
    REQUIRE(srv.start(cfg));
    httplib::Client cli("127.0.0.1", srv.port());
    cli.set_default_headers({{"Authorization", "Bearer t"}});

    auto res = cli.Get("/frame-budget?run=never-published");
    REQUIRE(res);
    CHECK(res->status == 404);
    CHECK(json::parse(res->body)["error"] == "unknown_run");

    FrameMetrics metrics;
    metrics.startRun("endpoint-run", 0);
    FrameSample one = sampleFor(FrameScene::Rail, 10);
    addMs(one, FramePhaseMetric::FrameInterval, 20);
    metrics.record(one);
    FrameSample two = sampleFor(FrameScene::Rail, 11);
    addMs(two, FramePhaseMetric::FrameInterval, 10);
    metrics.record(two);

    platform::recorder().flush();
    std::uint64_t oldestSeq = 0;
    std::uint64_t latestSeq = 0;
    platform::recorder().eventsRange(&oldestSeq, &latestSeq);
    CHECK(metrics.publish(true));
    platform::recorder().flush();
    std::vector<EventRecord> events(platform::Recorder::kEventCapacity);
    const std::size_t count =
        platform::recorder().eventsSince(latestSeq, events.data(), events.size());
    bool summaryFound = false;
    for (std::size_t i = 0; i < count; ++i) {
        if (events[i].code != static_cast<std::uint16_t>(EventCode::FrameBudgetSummary)) continue;
        summaryFound = true;
        CHECK(events[i].a == 2);
        CHECK(events[i].b == 1); // one 20 ms interval is over 16.6 ms
    }
    CHECK(summaryFound);
    CHECK(std::string(platform::eventCodeName(EventCode::FrameBudgetSummary)) ==
          "frame.budget.summary");

    res = cli.Get("/frame-budget?run=endpoint-run&seconds=30");
    REQUIRE(res);
    REQUIRE(res->status == 200);
    const json body = json::parse(res->body);
    CHECK(body["run"] == "endpoint-run");
    CHECK(body["startFrame"] == 10);
    CHECK(body["endFrame"] == 11);
    CHECK(body["frames"] == 2);
    CHECK(body["requestedSeconds"] == 30);
    CHECK(body["budgetMs"].get<double>() == doctest::Approx(16.6));
    CHECK(body["overBudgetFrames"] == 1);
    CHECK(body["window"]["scenes"]["rail"]["frames"] == 2);
    CHECK(body["window"]["scenes"]["rail"]["metrics"]["frameInterval"]["p95Ms"] ==
          doctest::Approx(20.0));
    CHECK(body["rolling"]["samples"] == 2);

    // The player JSON carries the same published snapshot under frameBudget.
    res = cli.Get("/state");
    REQUIRE(res);
    REQUIRE(res->status == 200);
    const json state = json::parse(res->body);
    CHECK(state["player"].contains("frameBudget"));
    CHECK(state["player"]["frameBudget"]["run"] == "endpoint-run");
    CHECK(state["player"]["frameBudget"]["scenes"]["rail"]["frames"] == 2);

    res = cli.Get("/frame-budget?run=endpoint-run&seconds=nope");
    REQUIRE(res);
    CHECK(res->status == 400);
    res = cli.Get("/frame-budget");
    REQUIRE(res);
    CHECK(res->status == 400);

    // The retained history is bounded: after four newer runs the old id is
    // expired and answers 404, never an empty 200.
    for (int i = 0; i < 4; ++i) {
        FrameMetrics other;
        const std::string runId = "expire-" + std::to_string(i);
        other.startRun(runId.c_str(), 0);
        FrameSample sample = sampleFor(FrameScene::EmptyHome, 1);
        addMs(sample, FramePhaseMetric::Render, 1);
        other.record(sample);
        CHECK(other.publish(false));
    }
    res = cli.Get("/frame-budget?run=endpoint-run");
    REQUIRE(res);
    CHECK(res->status == 404);
    CHECK(json::parse(res->body)["error"] == "unknown_run");
    srv.stop();
}
