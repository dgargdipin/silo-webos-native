// Strict single-lane Ether direct-play renewal state machine: completion
// fencing, single-flight rotation, seek-during-renewal re-probe, pinned
// validator/length/encoding/origin checks, named failure recovery and the one
// monotonic 20-second refill deadline (H4) that renewal never extends.
#include <doctest.h>

#include <chrono>
#include <string>

#include <nlohmann/json.hpp>

#include "ether/direct_play.hpp"
#include "ether/direct_play_renewal.hpp"

namespace {

using namespace std::chrono_literals;
using json = nlohmann::json;

constexpr const char* kMediaSecret = "MEDIA-SIG-SECRET";
constexpr const char* kRenewSecret = "rh_OLD_9f3c1A7b5D2e4F6a8B0c";
constexpr const char* kNewRenewSecret = "rh_NEW_7b2d9E4f1A6c8D3e5F0a";
constexpr const char* kEtag = "\"etag-1\"";

ether::DirectPlayGrant makeGrant(const std::string& grantId = "g_1",
                                 const std::string& edition = "ed_1",
                                 const std::string& rep = "rep_1", int64_t length = 4096,
                                 const std::string& etag = kEtag,
                                 const std::string& url =
                                     std::string("https://media.example/signed-resource?sig=") +
                                         kMediaSecret,
                                 const std::string& handle = kRenewSecret) {
    json doc{{"revision", 1},
             {"grant_id", grantId},
             {"kind", "direct_original"},
             {"selection", "explicit"},
             {"item_id", "12345"},
             {"edition_id", edition},
             {"representation_id", rep},
             {"byte_length", length},
             {"strong_etag", etag},
             {"content_encoding", "identity"},
             {"media_url", url},
             {"expires_at", "2026-12-15T20:15:00Z"},
             {"server_time", "2026-12-15T20:00:00Z"},
             {"renewal_handle", handle}};
    const auto parsed = ether::parseDirectPlayGrant(doc.dump());
    REQUIRE(parsed.ok());
    return parsed.value;
}

media::DirectPlayBinding bindingFrom(const ether::DirectPlayGrant& grant,
                                     uint64_t generation = 1) {
    media::DirectPlayBinding binding;
    REQUIRE(ether::directPlayBindingFromGrant(grant, "server|account|profile", "9001",
                                               generation, binding));
    return binding;
}

ether::DirectPlayRangeValidation goodValidation(const media::DirectPlayBinding& binding,
                                                int64_t start, int64_t end, int64_t total = 4096,
                                                const std::string& etag = kEtag,
                                                const std::string& encoding = "identity",
                                                const std::string& effectiveUrl = "") {
    ether::DirectPlayRangeValidation out;
    out.ok = true;
    out.requestedStart = start;
    out.requestedEnd = end;
    out.rangeStart = start;
    out.rangeEnd = end;
    out.totalLength = total;
    out.strongEtag = etag;
    out.contentEncoding = encoding;
    out.effectiveUrl = effectiveUrl.empty() ? binding.mediaUrl : effectiveUrl;
    return out;
}

const int64_t kMs = 1000000LL;
const int64_t kSec = 1000LL * kMs;

} // namespace

TEST_CASE("direct-play renewal: accepted range advances and stale completions are fenced") {
    const ether::DirectPlayGrant grant = makeGrant();
    const media::DirectPlayBinding binding = bindingFrom(grant);
    ether::DirectPlayRenewalCoordinator c;
    c.beginAttempt(1, binding, 0, 0);
    CHECK(c.grantGeneration() == 1);
    CHECK(c.refillDeadlineNs() == 20 * kSec);
    REQUIRE(c.beginRangeRequest(0, 1023));
    auto v = goodValidation(binding, 0, 1023);
    auto d = c.onRangeComplete(1, c.seekEpoch(), 1, 0, 1023, v, 10 * kMs);
    CHECK(d.action == ether::DirectPlayRenewalAction::AcceptedRange);
    CHECK(c.firstMissingByte() == 1024);

    // Wrong attempt / seek epoch / generation / requested range: all stale.
    REQUIRE(c.beginRangeRequest(1024, 2047));
    auto good = goodValidation(binding, 1024, 2047);
    CHECK(c.onRangeComplete(2, c.seekEpoch(), 1, 1024, 2047, good, 20 * kMs).action ==
          ether::DirectPlayRenewalAction::StaleIgnored);
    CHECK(c.onRangeComplete(1, c.seekEpoch() + 1, 1, 1024, 2047, good, 20 * kMs).action ==
          ether::DirectPlayRenewalAction::StaleIgnored);
    CHECK(c.onRangeComplete(1, c.seekEpoch(), 2, 1024, 2047, good, 20 * kMs).action ==
          ether::DirectPlayRenewalAction::StaleIgnored);
    CHECK(c.onRangeComplete(1, c.seekEpoch(), 1, 4096, 5119, good, 20 * kMs).action ==
          ether::DirectPlayRenewalAction::StaleIgnored);
    // Still admitted because none of the stale completions consumed the request.
    const auto accepted = c.onRangeComplete(1, c.seekEpoch(), 1, 1024, 2047, good, 20 * kMs);
    CHECK(accepted.action == ether::DirectPlayRenewalAction::AcceptedRange);
    CHECK(c.firstMissingByte() == 2048);
}

TEST_CASE("direct-play renewal: strict range expectation mismatch stops with named reason") {
    const ether::DirectPlayGrant grant = makeGrant();
    const media::DirectPlayBinding binding = bindingFrom(grant);
    const auto runCase = [&](const char* name, auto mutate, const char* reason) {
        CAPTURE(name);
        ether::DirectPlayRenewalCoordinator c;
        c.beginAttempt(1, binding, 0, 0);
        REQUIRE(c.beginRangeRequest(0, 1023));
        auto v = goodValidation(binding, 0, 1023);
        mutate(v);
        const auto d = c.onRangeComplete(1, c.seekEpoch(), 1, 0, 1023, v, 10 * kMs);
        REQUIRE(d.action == ether::DirectPlayRenewalAction::StopFailure);
        CHECK(d.reasonCode == reason);
        CHECK(d.recoveryActions == std::vector<std::string>{"Retry", "Versions", "Back"});
        CHECK(c.stopped());
        CHECK(d.detail.find(kMediaSecret) == std::string::npos);
        CHECK(d.detail.find(kRenewSecret) == std::string::npos);
        CHECK(c.safeSummary().find(kMediaSecret) == std::string::npos);
        CHECK(c.safeSummary().find(kRenewSecret) == std::string::npos);
        CHECK(c.safeSummary().find("etag-1") == std::string::npos);
    };
    runCase("length", [](auto& v) { v.totalLength += 1; }, "LENGTH_CHANGED");
    runCase("validator", [](auto& v) { v.strongEtag = "\"etag-2\""; }, "VALIDATOR_CHANGED");
    runCase("encoding", [](auto& v) { v.contentEncoding = "gzip"; },
            "IDENTITY_ENCODING_REQUIRED");
    runCase("origin",
            [](auto& v) { v.effectiveUrl = "https://evil.example/file?sig=x"; },
            "UNTRUSTED_ORIGIN");
    runCase("412", [](auto& v) {
        v.ok = false;
        v.reasonCode = "STRICT_GRANT_HTTP_412";
    }, "VALIDATOR_CHANGED");
    runCase("range", [](auto& v) {
        v.ok = false;
        v.reasonCode = "STRICT_GRANT_RANGE_REFUSED";
    }, "RANGE_UNSUPPORTED");
}

TEST_CASE("direct-play renewal: single-flight probe, seek re-probe and atomic rotation") {
    const ether::DirectPlayGrant grant = makeGrant();
    const media::DirectPlayBinding binding = bindingFrom(grant);
    ether::DirectPlayRenewalCoordinator c;
    c.beginAttempt(1, binding, 1024, 0);
    const int64_t deadline = c.refillDeadlineNs();
    REQUIRE(c.beginRangeRequest(1024, 2047));
    const auto stale = goodValidation(binding, 1024, 2047);
    const auto renew = c.beginRenewal(1, 1 * kSec);
    REQUIRE(renew.action == ether::DirectPlayRenewalAction::RequestRenewal);
    CHECK(renew.oldGrantGeneration == 1);
    CHECK(renew.seekEpoch == c.seekEpoch());
    CHECK(c.renewalInFlight());
    CHECK_FALSE(c.beginRangeRequest(2048, 3071)); // no old-generation reads
    const auto duplicate = c.beginRenewal(1, 1 * kSec + 1);
    CHECK(duplicate.action == ether::DirectPlayRenewalAction::RequestRenewal);
    CHECK(duplicate.alreadyInFlight);
    CHECK(c.onRangeComplete(1, c.seekEpoch(), 1, 1024, 2047, stale, 2 * kSec).action ==
          ether::DirectPlayRenewalAction::StaleIgnored);

    const ether::DirectPlayGrant rotated =
        makeGrant("g_2", "ed_1", "rep_1", 4096, kEtag,
                  "https://media.example/rotated-resource?sig=ROTATED-SECRET", kNewRenewSecret);
    const auto probe = c.onRenewalResponse(1, 1, &rotated, {}, {}, 2 * kSec);
    REQUIRE(probe.action == ether::DirectPlayRenewalAction::ProbeNewUrl);
    CHECK(probe.oldGrantGeneration == 1);
    CHECK(probe.newGrantGeneration == 2);
    CHECK(probe.probeOffset == 1024);
    REQUIRE(c.pendingCandidate() != nullptr);
    CHECK(c.pendingCandidate()->grantGeneration == 2);
    CHECK(c.refillDeadlineNs() == deadline);
    CHECK(c.grantGeneration() == 1); // not rotated until the new URL validates

    // Validation at the old offset after a seek is discarded and re-probed.
    const auto seek = c.onSeek(3000, 3 * kSec);
    REQUIRE(seek.action == ether::DirectPlayRenewalAction::ProbeNewUrl);
    CHECK(seek.probeOffset == 3000);
    CHECK(c.renewalInFlight()); // seek never cancels renewal
    auto oldOffset = goodValidation(*c.pendingCandidate(), 1024, 2047, 4096, kEtag, "identity",
                                    c.pendingCandidate()->mediaUrl);
    // A stale probe result is not a rotation: action is a re-probe at the new offset.
    const auto staleProbe =
        c.onProbeResult(1, 1, c.seekEpoch() - 1, 1024, oldOffset, 3 * kSec + 1 * kMs);
    REQUIRE(staleProbe.action == ether::DirectPlayRenewalAction::ProbeNewUrl);
    CHECK(staleProbe.probeOffset == 3000);
    CHECK(c.grantGeneration() == 1);

    auto valid = goodValidation(*c.pendingCandidate(), 3000, 4095);
    valid.requestedStart = 3000;
    valid.requestedEnd = 4095;
    const auto rotatedDecision =
        c.onProbeResult(1, 1, c.seekEpoch(), 3000, valid, 3 * kSec + 2 * kMs);
    REQUIRE(rotatedDecision.action == ether::DirectPlayRenewalAction::RotateAndRestart);
    CHECK(rotatedDecision.oldGrantGeneration == 1);
    CHECK(rotatedDecision.newGrantGeneration == 2);
    CHECK(c.grantGeneration() == 2);
    CHECK(c.seekEpoch() == seek.seekEpoch + 1);
    CHECK(c.firstMissingByte() == 3000); // restart at validated first missing
    CHECK(c.renewalsCompleted() == 1);
    CHECK(c.laneRestarts() == 1);
    CHECK_FALSE(c.renewalInFlight());
    CHECK(c.pendingCandidate() == nullptr);
    CHECK(c.refillDeadlineNs() == deadline);
    CHECK(c.safeSummary().find("ROTATED-SECRET") == std::string::npos);
    CHECK(c.safeSummary().find(kNewRenewSecret) == std::string::npos);
    // Old generation completions remain fenced after rotation.
    CHECK(c.onRangeComplete(1, rotatedDecision.seekEpoch, 1, 3000, 4095, valid,
                            4 * kSec).action == ether::DirectPlayRenewalAction::StaleIgnored);
    // New generation admits reads at the restarted offset.
    CHECK(c.beginRangeRequest(3000, 4095));
}

TEST_CASE("direct-play renewal: two-lane range keys both fence on renewal and out-of-order drain") {
    const ether::DirectPlayGrant grant = makeGrant();
    const media::DirectPlayBinding binding = bindingFrom(grant);
    ether::DirectPlayRenewalCoordinator c;
    c.beginAttempt(1, binding, 0, 0);
    // Both lanes share the attempt/seekEpoch/grantGeneration and are fenced
    // by their own requested range.
    REQUIRE(c.beginRangeRequest(0, 1023));
    REQUIRE(c.beginRangeRequest(1024, 2047));
    CHECK(c.activeRangeCount() == 2);
    auto second = goodValidation(binding, 1024, 2047);
    auto d = c.onRangeComplete(1, c.seekEpoch(), 1, 1024, 2047, second, 10 * kMs);
    CHECK(d.action == ether::DirectPlayRenewalAction::AcceptedRange);
    CHECK(c.firstMissingByte() == 0); // out-of-order does not advance committed boundary
    auto first = goodValidation(binding, 0, 1023);
    d = c.onRangeComplete(1, c.seekEpoch(), 1, 0, 1023, first, 11 * kMs);
    CHECK(d.action == ether::DirectPlayRenewalAction::AcceptedRange);
    CHECK(c.firstMissingByte() == 1024);
    c.advanceFirstMissingByte(2048); // contiguous drain through both validated windows
    CHECK(c.firstMissingByte() == 2048);
    CHECK(c.activeRangeCount() == 0);

    REQUIRE(c.beginRangeRequest(2048, 3071));
    REQUIRE(c.beginRangeRequest(3072, 4095));
    const auto renew = c.beginRenewal(1, 20 * kMs);
    REQUIRE(renew.action == ether::DirectPlayRenewalAction::RequestRenewal);
    CHECK(c.activeRangeCount() == 0);
    CHECK_FALSE(c.beginRangeRequest(2048, 3071));
    auto oldGen = goodValidation(binding, 3072, 4095);
    CHECK(c.onRangeComplete(1, c.seekEpoch(), 1, 3072, 4095, oldGen, 21 * kMs).action ==
          ether::DirectPlayRenewalAction::StaleIgnored);
}

TEST_CASE("direct-play renewal: new grant preservation failures stop with typed reasons") {
    const ether::DirectPlayGrant grant = makeGrant();
    const media::DirectPlayBinding binding = bindingFrom(grant);
    const auto runBadRenewal = [&](const char* name, auto mutate, const char* expected) {
        CAPTURE(name);
        ether::DirectPlayRenewalCoordinator c;
        c.beginAttempt(1, binding, 0, 0);
        const auto started = c.beginRenewal(1, 1 * kSec);
        REQUIRE(started.action == ether::DirectPlayRenewalAction::RequestRenewal);
        ether::DirectPlayGrant next = makeGrant(
            "g_2", "ed_1", "rep_1", 4096, kEtag,
            "https://media.example/rotated-resource?sig=ROTATED-SECRET", kNewRenewSecret);
        mutate(next);
        const auto d = c.onRenewalResponse(1, 1, &next, {}, {}, 2 * kSec);
        REQUIRE(d.action == ether::DirectPlayRenewalAction::StopFailure);
        CHECK(d.reasonCode == expected);
        CHECK(d.recoveryActions == std::vector<std::string>{"Retry", "Versions", "Back"});
        CHECK(c.stopped());
        CHECK(c.grantGeneration() == 1);
        CHECK(c.pendingCandidate() == nullptr);
        // No automatic rerun after a terminal renewal failure.
        CHECK(c.beginRenewal(1, 3 * kSec).action == ether::DirectPlayRenewalAction::StaleIgnored);
        CHECK(c.safeSummary().find(kMediaSecret) == std::string::npos);
    };
    runBadRenewal("edition", [](auto& g) { g.editionId = "ed_2"; }, "EDITION_CHANGED");
    runBadRenewal("representation", [](auto& g) { g.representationId = "rep_2"; },
                  "REPRESENTATION_CHANGED");
    runBadRenewal("length", [](auto& g) { g.byteLength += 1; }, "LENGTH_CHANGED");
    runBadRenewal("etag", [](auto& g) { g.strongEtag = "\"etag-2\""; }, "VALIDATOR_CHANGED");
    runBadRenewal("encoding", [](auto& g) { g.contentEncoding = "gzip"; },
                  "IDENTITY_ENCODING_REQUIRED");
    runBadRenewal("no rotation", [](auto& g) { g.grantId = "g_1"; }, "RENEWAL_NOT_ROTATED");
}

TEST_CASE("direct-play renewal: service renewal failure stops with recovery actions") {
    const ether::DirectPlayGrant grant = makeGrant();
    const media::DirectPlayBinding binding = bindingFrom(grant);
    for (const char* reason : {"AUTH_REVOKED", "DIRECT_PLAY_FORBIDDEN", "GRANT_SUPERSEDED",
                               "RENEWAL_EXPIRED", "VALIDATOR_CHANGED", "LENGTH_CHANGED",
                               "REPRESENTATION_CHANGED"}) {
        CAPTURE(reason);
        ether::DirectPlayRenewalCoordinator c;
        c.beginAttempt(1, binding, 0, 0);
        REQUIRE(c.beginRenewal(1, 1 * kSec).action ==
                ether::DirectPlayRenewalAction::RequestRenewal);
        const auto d =
            c.onRenewalResponse(1, 1, nullptr, reason,
                                "renewal failed with upstream https://provider.example/x?sig=MEDIA-SIG-SECRET",
                                2 * kSec);
        REQUIRE(d.action == ether::DirectPlayRenewalAction::StopFailure);
        CHECK(d.reasonCode == reason);
        CHECK(d.recoveryActions == std::vector<std::string>{"Retry", "Versions", "Back"});
        CHECK(d.detail.find(kMediaSecret) == std::string::npos);
        CHECK(c.stopped());
        // Never re-run Auto or continue old-generation ranges.
        CHECK(c.beginRenewal(1, 3 * kSec).action == ether::DirectPlayRenewalAction::StaleIgnored);
        REQUIRE(c.beginRangeRequest(0, 1023) == false);
    }
}

TEST_CASE("direct-play renewal: probe validation failures never rotate") {
    const ether::DirectPlayGrant grant = makeGrant();
    const media::DirectPlayBinding binding = bindingFrom(grant);
    const ether::DirectPlayGrant rotated =
        makeGrant("g_2", "ed_1", "rep_1", 4096, kEtag,
                  "https://media.example/rotated-resource?sig=ROTATED-SECRET", kNewRenewSecret);
    const auto runProbe = [&](const char* name, auto mutate, const char* expected) {
        CAPTURE(name);
        ether::DirectPlayRenewalCoordinator c;
        c.beginAttempt(1, binding, 512, 0);
        REQUIRE(c.beginRenewal(1, 1 * kSec).action ==
                ether::DirectPlayRenewalAction::RequestRenewal);
        const auto probe = c.onRenewalResponse(1, 1, &rotated, {}, {}, 2 * kSec);
        REQUIRE(probe.action == ether::DirectPlayRenewalAction::ProbeNewUrl);
        REQUIRE(c.pendingCandidate() != nullptr);
        auto v = goodValidation(*c.pendingCandidate(), 512, 1535, 4096, kEtag, "identity",
                                c.pendingCandidate()->mediaUrl);
        mutate(v);
        const auto d = c.onProbeResult(1, 1, c.seekEpoch(), 512, v, 3 * kSec);
        REQUIRE(d.action == ether::DirectPlayRenewalAction::StopFailure);
        CHECK(d.reasonCode == expected);
        CHECK(d.recoveryActions == std::vector<std::string>{"Retry", "Versions", "Back"});
        CHECK(c.grantGeneration() == 1);
        CHECK(c.renewalsCompleted() == 0);
        CHECK(c.pendingCandidate() == nullptr);
        CHECK(c.safeSummary().find("ROTATED-SECRET") == std::string::npos);
    };
    runProbe("length", [](auto& v) { v.totalLength = 4095; }, "LENGTH_CHANGED");
    runProbe("validator", [](auto& v) { v.strongEtag = "\"other\""; }, "VALIDATOR_CHANGED");
    runProbe("encoding", [](auto& v) { v.contentEncoding = "gzip"; },
             "IDENTITY_ENCODING_REQUIRED");
    runProbe("untrusted",
             [](auto& v) { v.effectiveUrl = "https://cdn.other/rotated-resource?sig=x"; },
             "UNTRUSTED_ORIGIN");
    runProbe("412", [](auto& v) {
        v.ok = false;
        v.reasonCode = "STRICT_GRANT_HTTP_412";
    }, "VALIDATOR_CHANGED");
    runProbe("wrong offset", [](auto& v) { v.rangeStart = 513; }, "RANGE_UNSUPPORTED");
}

TEST_CASE("direct-play renewal: one monotonic 20s refill deadline is never extended") {
    ether::DirectPlayRefillDeadline refill;
    refill.begin(0);
    CHECK(refill.deadlineNs() == 20 * kSec);
    refill.begin(19 * kSec + 900 * kMs); // renewal starting/refreshing never extends
    CHECK(refill.deadlineNs() == 20 * kSec);
    CHECK_FALSE(refill.expired(20 * kSec - 1));
    CHECK(refill.expired(20 * kSec));
    refill.reset();
    refill.begin(100 * kSec);
    CHECK(refill.deadlineNs() == 120 * kSec);

    for (const int64_t offset : {20 * kSec, 20 * kSec + 1 * kMs, 21 * kSec}) {
        CAPTURE(offset);
        const ether::DirectPlayGrant grant = makeGrant();
        const media::DirectPlayBinding binding = bindingFrom(grant);
        ether::DirectPlayRenewalCoordinator c;
        c.beginAttempt(1, binding, 0, 0);
        REQUIRE(c.beginRenewal(1, 19 * kSec + 900 * kMs).action ==
                ether::DirectPlayRenewalAction::RequestRenewal);
        const ether::DirectPlayGrant rotated =
            makeGrant("g_2", "ed_1", "rep_1", 4096, kEtag,
                      "https://media.example/rotated-resource?sig=ROTATED-SECRET",
                      kNewRenewSecret);
        // A renewal completes at 19.9x s and even rotates, but the deadline
        // still wins at >= 20 s with no playable bytes.
        const auto probe = c.onRenewalResponse(
            1, 1, &rotated, {}, {}, 19 * kSec + 900 * kMs);
        REQUIRE(probe.action == ether::DirectPlayRenewalAction::ProbeNewUrl);
        auto v = goodValidation(*c.pendingCandidate(), 0, 1023, 4096, kEtag, "identity",
                                c.pendingCandidate()->mediaUrl);
        const auto rotatedDecision =
            c.onProbeResult(1, 1, c.seekEpoch(), 0, v, 19 * kSec + 950 * kMs);
        REQUIRE(rotatedDecision.action == ether::DirectPlayRenewalAction::RotateAndRestart);
        const auto deadline = c.onDeadlineCheck(offset);
        REQUIRE(deadline.action == ether::DirectPlayRenewalAction::StopFailure);
        CHECK(deadline.reasonCode == "REFILL_TIMEOUT");
        CHECK(deadline.recoveryActions ==
              std::vector<std::string>{"Retry", "Versions", "Back"});
        CHECK(c.stopped());
    }

    // A valid new URL probe landing exactly at the deadline also fails:
    // renewal never buys time.
    const ether::DirectPlayGrant grant = makeGrant();
    const media::DirectPlayBinding binding = bindingFrom(grant);
    ether::DirectPlayRenewalCoordinator c;
    c.beginAttempt(1, binding, 0, 0);
    REQUIRE(c.beginRenewal(1, 19 * kSec).action ==
            ether::DirectPlayRenewalAction::RequestRenewal);
    const ether::DirectPlayGrant rotated = makeGrant(
        "g_2", "ed_1", "rep_1", 4096, kEtag,
        "https://media.example/rotated-resource?sig=ROTATED-SECRET", kNewRenewSecret);
    const auto probe = c.onRenewalResponse(1, 1, &rotated, {}, {}, 19 * kSec + 500 * kMs);
    REQUIRE(probe.action == ether::DirectPlayRenewalAction::ProbeNewUrl);
    auto v = goodValidation(*c.pendingCandidate(), 0, 1023, 4096, kEtag, "identity",
                            c.pendingCandidate()->mediaUrl);
    const auto d = c.onProbeResult(1, 1, c.seekEpoch(), 0, v, 20 * kSec);
    REQUIRE(d.action == ether::DirectPlayRenewalAction::StopFailure);
    CHECK(d.reasonCode == "REFILL_TIMEOUT");
    CHECK(c.grantGeneration() == 1);
    CHECK(c.pendingCandidate() == nullptr);
}
