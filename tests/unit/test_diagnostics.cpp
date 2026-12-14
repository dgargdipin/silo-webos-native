#include <doctest.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <new>
#include <string>
#include <thread>
#include <vector>

#include "alloc_counter.hpp"
#include "platform/diagnostics.hpp"

namespace {

using platform::EventCode;
using platform::EventRecord;
using platform::Evidence;
using platform::Level;
using platform::ProducerSlot;
using platform::Recorder;
using platform::RouteId;

std::int64_t steadyNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

std::vector<EventRecord> published(Recorder& recorder) {
    recorder.flush();
    std::vector<EventRecord> events(Recorder::kEventCapacity);
    const std::size_t count = recorder.eventsSince(0, events.data(), events.size());
    events.resize(count);
    return events;
}

std::size_t countCode(const std::vector<EventRecord>& events, EventCode code) {
    std::size_t count = 0;
    for (const EventRecord& event : events)
        if (event.code == static_cast<std::uint16_t>(code)) ++count;
    return count;
}

} // namespace

TEST_CASE("an event records sequence, both clocks, level, subsystem and code") {
    Recorder recorder;
    const std::int64_t monoBefore = steadyNs();
    recorder.record(ProducerSlot::Frame, EventCode::CommandCompleted,
                    {.level = Level::Info,
                     .evidence = Evidence::Observed,
                     .routeBefore = RouteId::Shell,
                     .routeAfter = RouteId::Sources,
                     .framePhase = platform::FramePhase::CommandApply,
                     .attempt = 7,
                     .segment = 2,
                     .pipelineGeneration = 5,
                     .trackRevision = 3,
                     .commandId = 11,
                     .a = 2300,
                     .b = 1642000});
    const std::int64_t monoAfter = steadyNs();
    const auto events = published(recorder);
    REQUIRE(events.size() == 1);
    const EventRecord& event = events[0];
    CHECK(event.seq == 1); // the reporter assigns the publication cursor
    CHECK(static_cast<std::int64_t>(event.monoNs) >= monoBefore);
    CHECK(static_cast<std::int64_t>(event.monoNs) <= monoAfter);
    CHECK(event.level == static_cast<std::uint8_t>(Level::Info));
    CHECK(event.subsystem == static_cast<std::uint8_t>(platform::Subsystem::App));
    CHECK(std::string(platform::eventCodeName(EventCode::CommandCompleted)) ==
          "command.completed");
    CHECK(event.evidence == static_cast<std::uint8_t>(Evidence::Observed));
    CHECK(event.producer == static_cast<std::uint8_t>(ProducerSlot::Frame));
    CHECK(event.routeBefore == static_cast<std::uint8_t>(RouteId::Shell));
    CHECK(event.routeAfter == static_cast<std::uint8_t>(RouteId::Sources));
    CHECK(event.framePhase == static_cast<std::uint8_t>(platform::FramePhase::CommandApply));
    CHECK(event.attempt == 7);
    CHECK(event.segment == 2);
    CHECK(event.pipelineGeneration == 5);
    CHECK(event.trackRevision == 3);
    CHECK(event.commandId == 11);
    CHECK(event.a == 2300);
    CHECK(event.b == 1642000);

    // Wall time is derived from the anchor, not read per event.
    bool utcKnown = false;
    const std::int64_t utcMs = recorder.utcMsFor(static_cast<std::int64_t>(event.monoNs), &utcKnown);
    CHECK(utcKnown);
    const std::int64_t wall = std::chrono::duration_cast<std::chrono::milliseconds>(
                                  std::chrono::system_clock::now().time_since_epoch())
                                  .count();
    CHECK(utcMs <= wall + 5);
    CHECK(utcMs >= wall - 5000);

    // Sequence is monotonic and gap-free across producers.
    recorder.record(ProducerSlot::Io, EventCode::IoCloseStarted);
    recorder.record(ProducerSlot::Session, EventCode::SessionStopStarted);
    const auto more = published(recorder);
    REQUIRE(more.size() == 3);
    CHECK(more[1].seq == 2);
    CHECK(more[2].seq == 3);
}

TEST_CASE("a full producer queue drops and counts instead of blocking") {
    Recorder recorder;
    // The reporter drains 256 records per 100 ms; a producer in a tight loop is
    // thousands of times faster, so the bounded handoff must refuse, not wait.
    constexpr int kAttempts = 100000;
    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < kAttempts; ++i)
        recorder.record(ProducerSlot::Frame, EventCode::CommandAdmitted, {.commandId = 1});
    const auto elapsed = std::chrono::steady_clock::now() - start;
    recorder.flush();
    const platform::RecorderCounters counters = recorder.counters();
    // The producer was never blocked: 100k refused packets take microseconds, not
    // a reporter cycle.
    CHECK(elapsed < std::chrono::seconds(2));
    CHECK(counters.producerDrops > 0);
    // Nothing disappeared silently: every attempt was published, gated or counted.
    CHECK(counters.attempted ==
          counters.published + counters.producerDrops + counters.suppressed);
    // The loss is reported through the recorder's own channel on publication.
    bool reported = false;
    std::vector<EventRecord> critical(Recorder::kCriticalCapacity);
    const std::size_t criticalCount = recorder.criticalEvents(critical.data(), critical.size());
    for (std::size_t i = 0; i < criticalCount; ++i)
        if (critical[i].code == static_cast<std::uint16_t>(EventCode::RecorderProducerDrop))
            reported = true;
    CHECK(reported);
}

TEST_CASE("since returns only newer events, bounded by the limit") {
    Recorder recorder;
    for (int i = 0; i < 10; ++i) {
        recorder.record(ProducerSlot::Frame, EventCode::CommandCompleted, {.a = i});
        recorder.flush();
    }
    EventRecord events[3];
    // Strictly newer: the event at seq 4 is not repeated.
    const std::size_t count = recorder.eventsSince(4, events, 3);
    REQUIRE(count == 3);
    CHECK(events[0].seq == 5);
    CHECK(events[1].seq == 6);
    CHECK(events[2].seq == 7);
    CHECK(events[0].a == 4);
    CHECK(events[2].a == 6);
    CHECK(recorder.eventsSince(10, events, 3) == 0); // the newest cursor has nothing newer
    CHECK(recorder.eventsSince(0, nullptr, 3) == 0);

    std::uint64_t oldestSeq = 0;
    std::uint64_t latestSeq = 0;
    recorder.eventsRange(&oldestSeq, &latestSeq);
    CHECK(oldestSeq == 1);
    CHECK(latestSeq == 10);
}

TEST_CASE("a wrapped event ring reports a gap instead of hiding it") {
    Recorder recorder;
    constexpr int kOverflow = Recorder::kEventCapacity + 100;
    for (int i = 0; i < kOverflow; ++i) {
        recorder.record(ProducerSlot::Frame, EventCode::AppFrameLoopStarted);
        if (i % 200 == 199) recorder.flush();
    }
    recorder.flush();
    std::uint64_t oldestSeq = 0;
    std::uint64_t latestSeq = 0;
    recorder.eventsRange(&oldestSeq, &latestSeq);
    REQUIRE(latestSeq == kOverflow);
    CHECK(oldestSeq == static_cast<std::uint64_t>(kOverflow) - Recorder::kEventCapacity + 1);
    CHECK(recorder.counters().overwritten == static_cast<std::uint64_t>(kOverflow) -
                                                 Recorder::kEventCapacity);
    // A stale cursor is never answered with events the ring already replaced.
    EventRecord first{};
    REQUIRE(recorder.eventsSince(1, &first, 1) == 1);
    CHECK(first.seq == oldestSeq);
    // The newest cursor asks for nothing.
    CHECK(recorder.eventsSince(latestSeq, &first, 1) == 0);
}

TEST_CASE("an error burst cannot erase the independent sample history") {
    Recorder recorder;
    // One sample interval of real time, then a burst that wraps the event ring.
    std::this_thread::sleep_for(std::chrono::milliseconds(1100));
    recorder.flush();
    std::vector<platform::Sample> samples(Recorder::kSampleCapacity);
    const std::size_t before = recorder.samplesWithin(60'000'000'000LL, samples.data(),
                                                      samples.size());
    REQUIRE(before >= 1);

    for (int i = 0; i < Recorder::kEventCapacity + 512; ++i) {
        recorder.record(ProducerSlot::Frame, EventCode::SessionStopFailed,
                        {.level = Level::Error});
        if (i % 200 == 199) recorder.flush();
    }
    recorder.flush();

    // The event ring wrapped; the sample history did not move.
    const std::size_t after = recorder.samplesWithin(60'000'000'000LL, samples.data(),
                                                     samples.size());
    CHECK(after >= before);
    CHECK(recorder.counters().overwritten > 0);
    // The reserved critical history kept the errors the event ring overwrote.
    std::vector<EventRecord> critical(Recorder::kCriticalCapacity);
    const std::size_t criticalCount = recorder.criticalEvents(critical.data(), critical.size());
    CHECK(criticalCount > 0);
    for (std::size_t i = 0; i < criticalCount; ++i)
        CHECK(critical[i].level >= static_cast<std::uint8_t>(Level::Warn));
}

TEST_CASE("a detail level change takes effect for the next record") {
    Recorder recorder;
    CHECK(recorder.detailLevel() == Level::Info);
    // Debug is below the default floor: gated and counted, not published.
    recorder.record(ProducerSlot::Frame, EventCode::CommandAdmitted,
                    {.level = Level::Debug});
    recorder.flush();
    CHECK(recorder.counters().published == 0);
    CHECK(recorder.counters().suppressed == 1);

    recorder.setDetailLevel(Level::Debug);
    recorder.record(ProducerSlot::Frame, EventCode::CommandAdmitted,
                    {.level = Level::Debug});
    recorder.flush();
    CHECK(recorder.counters().published == 1);

    // The mandatory channel (info and above) is never gated by verbosity.
    recorder.setDetailLevel(Level::Fatal);
    recorder.record(ProducerSlot::Frame, EventCode::CommandCompleted, {.level = Level::Info});
    recorder.record(ProducerSlot::Frame, EventCode::CommandRejected, {.level = Level::Warn});
    recorder.flush();
    CHECK(recorder.counters().published == 3);
}

TEST_CASE("a stalled frame is reported once, with its last phase, and recovers once") {
    Recorder recorder;
    recorder.setActive(true);
    recorder.frameHeartbeat(platform::FramePhase::PipelineUnload, 41);
    recorder.flush();

    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    recorder.flush();
    auto events = published(recorder);
    REQUIRE(countCode(events, EventCode::AppFrameProgressLate) == 1);
    for (const EventRecord& event : events) {
        if (event.code != static_cast<std::uint16_t>(EventCode::AppFrameProgressLate)) continue;
        CHECK(event.level == static_cast<std::uint8_t>(Level::Warn));
        CHECK(event.framePhase ==
              static_cast<std::uint8_t>(platform::FramePhase::PipelineUnload));
        CHECK(event.a >= Recorder::kFrameLateMs);
    }
    // Still stalled: no second warning for the same gap.
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    recorder.flush();
    CHECK(countCode(published(recorder), EventCode::AppFrameProgressLate) == 1);

    // Progress resumes: exactly one recovery event.
    recorder.frameHeartbeat(platform::FramePhase::Swap, 42);
    recorder.flush();
    CHECK(countCode(published(recorder), EventCode::AppFrameProgressRecovered) == 1);

    // A suspended (inactive) app is not a stalled one.
    recorder.setActive(false);
    const std::size_t before = published(recorder).size();
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    recorder.flush();
    CHECK(published(recorder).size() == before);
}

TEST_CASE("the producer path allocates nothing after construction") {
    Recorder recorder; // construction allocates every ring once
    recorder.record(ProducerSlot::Frame, EventCode::AppBoot); // warm-up
    recorder.flush();

    const std::size_t before = testsupport::testAllocationCount();
    for (int i = 0; i < 1000; ++i) {
        recorder.record(ProducerSlot::Frame, EventCode::CommandCompleted,
                        {.routeBefore = RouteId::Shell, .attempt = 1, .a = i, .b = i * 2});
        recorder.frameHeartbeat(platform::FramePhase::Render, static_cast<std::uint64_t>(i));
    }
    // Producer work is a fixed-record copy plus atomic indices: no heap, ever.
    // (The reporter publishes concurrently; it allocates nothing either.)
    CHECK(testsupport::testAllocationCount() == before);
    CHECK(recorder.counters().attempted >= 1001);
}
