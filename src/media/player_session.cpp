#include "media/player_session.hpp"

#include <atomic>
#include <cctype>
#include <chrono>
#include <utility>

#include "media/redact.hpp"
#include "player/load_payload.hpp"

namespace media {
namespace {

constexpr int kTeardownTimeoutMs = 1500;

std::string namedReasonCode(const std::string& error) {
    for (const char* prefix : {"STRICT_GRANT_LENGTH_MISMATCH", "STRICT_GRANT_ETAG_MISMATCH",
                               "STRICT_GRANT_ENCODING_MISMATCH", "STRICT_GRANT_UNTRUSTED_REDIRECT",
                               "STRICT_GRANT_MEDIA_URL_MISMATCH", "STRICT_GRANT_MEDIA_AUTH_REFUSED",
                               "STRICT_GRANT_HTTP_412", "STRICT_GRANT_RANGE_REFUSED",
                               "DIRECT_PLAY_BYTES_UNVERIFIED"}) {
        if (error.find(prefix) != std::string::npos) return prefix;
    }
    // Frozen renew/identity failure vocabulary from the live renewal state
    // machine (endtoend-ruling §1.4/§3.3). Named before the generic fallback.
    for (const char* code : {"VALIDATOR_CHANGED", "LENGTH_CHANGED", "EDITION_CHANGED",
                             "REPRESENTATION_CHANGED", "IDENTITY_ENCODING_REQUIRED",
                             "UNTRUSTED_ORIGIN", "AUTH_REQUIRED", "AUTH_REVOKED",
                             "DIRECT_PLAY_FORBIDDEN", "RENEWAL_EXPIRED", "GRANT_REVOKED",
                             "GRANT_SUPERSEDED", "INVALID_RENEWAL", "RENEWAL_NOT_ROTATED",
                             "RENEWAL_IDENTITY_MISMATCH", "RANGE_UNSUPPORTED",
                             "PROVIDER_UNAVAILABLE", "DIRECT_PLAY_UNAVAILABLE",
                             "REFILL_TIMEOUT"}) {
        if (error.find(code) != std::string::npos) return code;
    }
    return "DIRECT_PLAY_UNAVAILABLE";
}

int64_t steadyNowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// Direct-play failure detail in evidence/state is redacted: whole URI-shaped
// tokens (provider host included) are masked, then generic redaction scrubs
// credentials and assignments. Never exposes media URL, raw validator, handle
// or bearer token.
std::string redactDirectPlayFailure(const std::string& text) {
    std::string out = text;
    std::size_t at = 0;
    while ((at = out.find("://", at)) != std::string::npos) {
        std::size_t begin = at;
        while (begin > 0 &&
               (std::isalnum(static_cast<unsigned char>(out[begin - 1])) ||
                out[begin - 1] == '+' || out[begin - 1] == '-' || out[begin - 1] == '.')) {
            --begin;
        }
        std::size_t end = at + 3;
        while (end < out.size() && out[end] != ' ' && out[end] != '\t' &&
               out[end] != '\r' && out[end] != '\n' && out[end] != '"' &&
               out[end] != '\'' && out[end] != '<' && out[end] != '>' &&
               out[end] != '{' && out[end] != '}' && out[end] != '`')
            ++end;
        out.replace(begin, end - begin, "***");
        at = begin + 3;
    }
    return media::redactText(out);
}

void refreshDirectPlayClaim(SessionSnapshot& snapshot) {
    DirectPlayEvidence& dp = snapshot.directPlay;
    if (!dp.active) return;
    dp.playing = dp.playing && dp.bytesVerified && snapshot.playingObserved && snapshot.firstFrameSeen &&
                 dp.failureReason.empty();
    dp.originalFileClaim = dp.playing;
    dp.claim = dp.playing ? std::string(kDirectPlayOriginalFileClaim) : std::string();
}

// Attempt ids are process-wide, never per session: one long-lived worker
// refuses a session id it already opened, and retained evidence refuses a
// reused attempt, so a new PlayerSession must not restart at 1.
uint64_t allocateAttempt() {
    static std::atomic<uint64_t> next{0};
    return ++next;
}

} // namespace

PlayerSession::PlayerSession(player::MediaIo& io,
                             std::unique_ptr<player::PipelineAdapter> pipeline,
                             SessionConfig cfg)
    : io_(io), pipeline_(std::move(pipeline)), cfg_(cfg) {}

PlayerSession::~PlayerSession() {
    // A teardown already running on the attempt's own thread is joined here: the
    // frame loop it freed never waits for it, and the worker must not outlive the
    // object it reads.
    if (teardownThread_.joinable()) teardownThread_.join();
    if (teardown_.started) return; // the attempt's resources were already reclaimed
    if (subtitle_) subtitle_->stop();
    if (pipelineLoaded_ && pipeline_) {
        std::string err;
        pipeline_->unload(500, err);
        pipelineLoaded_ = false;
    }
    if (ioOpen_) {
        // The producer reclaims asynchronously; nothing is joined here.
        io_.cancel(key_);
        io_.close(key_);
    }
}

void PlayerSession::terminal(const std::string& why, SessionOutcome outcome) {
    snapshot_.phase = SessionPhase::Terminal;
    if (snapshot_.outcome == SessionOutcome::None) snapshot_.outcome = outcome;
    if (snapshot_.directPlay.active && outcome == SessionOutcome::Failed)
        snapshot_.error = redactDirectPlayFailure(why);
    else
        snapshot_.error = why;
    snapshot_.state = outcome == SessionOutcome::Failed ? SessionState::Failed
                                                        : SessionState::Stopped;
    if (snapshot_.directPlay.active && outcome == SessionOutcome::Failed &&
        snapshot_.directPlay.failureReason.empty()) {
        snapshot_.directPlay.failureReason = snapshot_.error;
        snapshot_.directPlay.reasonCode = namedReasonCode(why);
    }
    if (refillDeadlineActive_ && directPlayControl_) {
        directPlayControl_->endRefillDeadline();
        refillDeadlineActive_ = false;
    }
    refreshDirectPlayClaim(snapshot_);
    updateAdaptiveActivity();
}

void PlayerSession::updateAdaptiveActivity() {
    if (!adaptiveControl_) return;
    player::RangeAvio::PlaybackTransportControl::Activity a;
    const SessionPhase p = snapshot_.phase;
    a.paused = p == SessionPhase::Paused || p == SessionPhase::Pausing;
    a.seeking = p == SessionPhase::Seeking || p == SessionPhase::Switching;
    // Genuine sustained playback demand only. Loading/Starting are startup
    // fill (not steady playback demand) and Draining is near EOF; counting
    // them made startup latency look like slow sustained transport.
    a.readDemandActive = p == SessionPhase::Playing && !a.paused && !a.seeking;
    const int64_t nearEofNs = 10LL * 1000 * 1000 * 1000;
    a.nearEof = p == SessionPhase::Draining ||
                (snapshot_.durationNs > 0 && snapshot_.hasPosition &&
                 snapshot_.durationNs - snapshot_.positionNs <= nearEofNs);
    if (!a.readDemandActive || p == SessionPhase::Seeking || p == SessionPhase::Switching) {
        // Pause/seek breaks the demand meter's continuity; do not bridge a
        // position jump into a new playback measurement. A seek also starts a
        // new region whose local bitrate is measured afresh rather than
        // reusing the pre-seek region's estimate.
        demandSampleValid_ = false;
    }
    if (p == SessionPhase::Seeking || p == SessionPhase::Switching)
        measuredDemandBytesPerSecond_ = 0.0;
    if (a.readDemandActive && p == SessionPhase::Playing && snapshot_.hasPosition &&
        snapshot_.positionVerified && snapshot_.io) {
        const int64_t posNs = snapshot_.positionNs;
        const uint64_t bytesRead = snapshot_.io->bytesRead;
        if (demandSampleValid_) {
            const int64_t dPos = posNs - demandLastPositionNs_;
            const int64_t dBytes = bytesRead >= demandLastBytesRead_
                                       ? static_cast<int64_t>(bytesRead - demandLastBytesRead_)
                                       : 0;
            if (dPos > 0 && dPos <= 5LL * 1000 * 1000 * 1000 && dBytes > 0) {
                const double sample =
                    static_cast<double>(dBytes) / (static_cast<double>(dPos) / 1e9);
                if (sample > 0.0 && sample < 2e9) {
                    measuredDemandBytesPerSecond_ =
                        measuredDemandBytesPerSecond_ <= 0.0
                            ? sample
                            : measuredDemandBytesPerSecond_ * 0.75 + sample * 0.25;
                }
            } else if (dPos < 0 || dPos > 5LL * 1000 * 1000 * 1000) {
                // A discontinuity not flagged by phase (late seek) restarts the
                // local measurement instead of blending two regions.
                measuredDemandBytesPerSecond_ = 0.0;
            }
        }
        demandLastPositionNs_ = posNs;
        demandLastBytesRead_ = bytesRead;
        demandSampleValid_ = true;
    }
    if (snapshot_.durationNs > 0) {
        if (measuredDemandBytesPerSecond_ > 0.0) {
            // Local measured demand from actual bytes read per verified media
            // second; file-average bytes/duration is only the initial fallback
            // before one measured playback interval exists.
            a.estimatedForwardDemandBytesPerSecond = measuredDemandBytesPerSecond_;
        } else {
            double bytes = 0.0;
            if (snapshot_.directPlay.active && snapshot_.directPlay.byteLength > 0)
                bytes = static_cast<double>(snapshot_.directPlay.byteLength);
            else if (snapshot_.io && snapshot_.io->totalBytes > 0)
                bytes = static_cast<double>(snapshot_.io->totalBytes);
            if (bytes > 0.0)
                a.estimatedForwardDemandBytesPerSecond =
                    bytes / (static_cast<double>(snapshot_.durationNs) / 1e9);
        }
    }
    uint64_t retained = 0;
    if (snapshot_.bufferedVideoBytes > 0)
        retained += static_cast<uint64_t>(snapshot_.bufferedVideoBytes);
    if (snapshot_.bufferedAudioBytes > 0)
        retained += static_cast<uint64_t>(snapshot_.bufferedAudioBytes);
    a.externalRetainedBytes = retained;
    a.rebufferCount = snapshot_.holdCount;
    adaptiveControl_->setActivity(a);
}

void PlayerSession::terminalFailure(const std::string& why) {
    terminal(why, SessionOutcome::Failed);
}

void PlayerSession::publishRoute() {
    snapshot_.disposition = route_.disposition;
    snapshot_.audioCandidates = route_.audioCandidates;
    snapshot_.videoStream = route_.videoStreamIndex;
    snapshot_.audioStream = route_.audio.streamIndex;
    snapshot_.durationNs = route_.durationNs;
}

void PlayerSession::publish() {
    if (core_) {
        // The core's route is the one it admits and feeds: it moves only when a
        // switch (or its rollback) settles, and it names NO track when neither
        // route could be established. Taking it before the route is published
        // keeps a failed switch from reporting the track it used to decode.
        route_.audio = core_->route().audio;
    }
    publishRoute();
    // The subtitle worker's facts belong to the attempt whatever its phase: an
    // attempt that never used subtitles publishes the honest "none"/null object.
    snapshot_.subtitles = subtitleState();
    // Transport evidence belongs to the attempt whatever its phase; the media
    // producer publishes a lock-protected snapshot, never the live demuxer.
    snapshot_.io = io_.ioStats();
    if (snapshot_.directPlay.active && directPlayControl_) {
        const auto status = directPlayControl_->status();
        if (status.valid) {
            snapshot_.directPlay.renewals = status.renewals;
            if (status.grantGeneration != 0)
                snapshot_.directPlay.grantGeneration = status.grantGeneration;
        }
        const bool refilling = snapshot_.holdReason == player::HoldReason::Refilling;
        if (refilling && !refillDeadlineActive_) {
            directPlayControl_->beginRefillDeadline(steadyNowNs());
            refillDeadlineActive_ = true;
        } else if (!refilling && refillDeadlineActive_) {
            directPlayControl_->endRefillDeadline();
            refillDeadlineActive_ = false;
        }
    }
    if (!core_) {
        // Terminal state published by teardown, an open failure or an owed
        // audio choice.
        refreshDirectPlayClaim(snapshot_);
        updateAdaptiveActivity();
        return;
    }
    // The track the pipeline is proven to decode comes from the selection
    // result, never from the request.
    // A failed audio switch may have reloaded the old track under a new
    // producer revision without another viewer action.
    key_ = core_->attemptKey();
    audioSelection_ = core_->audioSelection();
    if (audioSelection_.activeIndex >= 0) snapshot_.audioStream = audioSelection_.activeIndex;
    const player::CoreSnapshot& c = core_->snapshot();
    const player::PipelineStats st = pipeline_ ? pipeline_->stats() : player::PipelineStats{};
    // A PLAYING callback and one frozen frame do not establish progression.
    const bool advanced = snapshot_.segment == c.segment && snapshot_.hasObservedPosition &&
                          c.hasPresentation && c.presentationNs > snapshot_.observedPositionNs;
    snapshot_.directPlay.playing = snapshot_.segment == c.segment &&
                                   (advanced || snapshot_.directPlay.playing);
    snapshot_.segment = c.segment;
    snapshot_.holdReason = c.holdReason;
    snapshot_.terminalReason = c.terminalReason;
    snapshot_.holdSinceNs = c.holdSinceNs;
    snapshot_.holdCount = c.holdCount;
    snapshot_.underruns = c.underruns;
    snapshot_.bufferedVideoBytes = c.bufferedVideoBytes;
    snapshot_.bufferedAudioBytes = c.bufferedAudioBytes;
    snapshot_.loadCompleted = st.loaded;
    snapshot_.playAccepted = st.playAccepted;
    snapshot_.playingObserved = st.playingObserved;
    snapshot_.requestedPositionNs = c.requestedStartNs;
    snapshot_.hasObservedPosition = c.hasPresentation;
    snapshot_.observedPositionNs = c.hasPresentation ? c.presentationNs : 0;
    // Keep the landing in diagnostics, but wait for motion before publishing
    // it as a new checkpoint. A stalled seek into the credits is not a finish.
    snapshot_.hasPosition = c.hasVerifiedPosition &&
                            (!c.hasLanding || c.verifiedPositionNs > c.landingNs);
    snapshot_.positionNs = snapshot_.hasPosition ? c.verifiedPositionNs : 0;
    snapshot_.positionVerified = snapshot_.hasPosition;
    snapshot_.hasLanding = c.hasLanding;
    snapshot_.landingNs = c.landingNs;
    snapshot_.landingTargetNs = c.landingTargetNs;
    snapshot_.firstFrameSeen = c.firstFrameSeen;
    snapshot_.hdr = c.hdr;
    snapshot_.fedVideo = c.fedVideo;
    snapshot_.fedAudio = c.fedAudio;
    snapshot_.skipped = c.skipped;
    snapshot_.refused = c.refused;
    snapshot_.stale = c.stale;
    if (!c.error.empty()) snapshot_.error = c.error;

    // Completion is observed, never set by an operation: the phase follows
    // the core's own state and the pipeline evidence behind it.
    const bool cleanupOwed = pipelineLoaded_;
    switch (c.state) {
        case player::CoreState::Idle:
            break;
        case player::CoreState::Loading:
            snapshot_.phase = st.loaded ? SessionPhase::Starting : SessionPhase::Loading;
            break;
        case player::CoreState::Playing:
            snapshot_.phase = c.seekPending ? SessionPhase::Seeking : SessionPhase::Playing;
            break;
        case player::CoreState::Paused:
            // A paused seek stays Paused: Seeking would refuse the resume that
            // is the only way a paused pipeline moves again. The pending
            // landing stays visible as hasLanding/hasPosition being false.
            snapshot_.phase = SessionPhase::Paused;
            break;
        case player::CoreState::Draining:
            snapshot_.phase = SessionPhase::Draining;
            break;
        case player::CoreState::Done:
            snapshot_.phase = SessionPhase::Terminal;
            if (snapshot_.outcome == SessionOutcome::None)
                snapshot_.outcome = SessionOutcome::NaturalEnd;
            break;
        case player::CoreState::Failed:
            snapshot_.phase = SessionPhase::Terminal;
            if (snapshot_.outcome == SessionOutcome::None)
                snapshot_.outcome = c.cancelled ? SessionOutcome::Cancelled
                                                : SessionOutcome::Failed;
            break;
    }
    if (snapshot_.phase == SessionPhase::Terminal) {
        snapshot_.cleanup = cleanupOwed ? CleanupResult::Pending : CleanupResult::NotRequired;
        if (snapshot_.directPlay.active && snapshot_.outcome == SessionOutcome::Failed) {
            if (!snapshot_.error.empty())
                snapshot_.error = redactDirectPlayFailure(snapshot_.error);
            if (snapshot_.directPlay.failureReason.empty() && !snapshot_.error.empty()) {
                snapshot_.directPlay.failureReason = snapshot_.error;
                snapshot_.directPlay.reasonCode = namedReasonCode(snapshot_.error);
            }
        }
    }

    switch (snapshot_.phase) {
        case SessionPhase::Idle:
            snapshot_.state = SessionState::Idle;
            break;
        case SessionPhase::Opening:
        case SessionPhase::ChoosingAudio:
        case SessionPhase::AwaitingStartDecision:
        case SessionPhase::Preparing:
        case SessionPhase::Loading:
        case SessionPhase::Starting:
            snapshot_.state = SessionState::Ready;
            break;
        case SessionPhase::Paused:
            snapshot_.state = SessionState::Paused;
            break;
        case SessionPhase::Terminal:
            snapshot_.state = snapshot_.outcome == SessionOutcome::Failed ? SessionState::Failed
                                                                         : SessionState::Stopped;
            break;
        default:
            snapshot_.state = SessionState::Playing;
            break;
    }
    refreshDirectPlayClaim(snapshot_);
    updateAdaptiveActivity();
}

bool PlayerSession::open(const PlaybackRequest& request, std::string& error) {
    return begin(request, -1, error);
}

bool PlayerSession::openWithAudio(const PlaybackRequest& request, int audioStreamIndex,
                                  std::string& error) {
    return begin(request, audioStreamIndex, error);
}

bool PlayerSession::begin(const PlaybackRequest& request, int audioStreamIndex,
                          std::string& error) {
    if (snapshot_.phase != SessionPhase::Idle) {
        // A live or not-yet-cleaned attempt is not replaced by a second open:
        // the caller must stop it first. A terminal attempt whose cleanup
        // already resolved may be replaced by a new attempt.
        const bool reusable = snapshot_.phase == SessionPhase::Terminal &&
                              snapshot_.cleanup != CleanupResult::Pending;
        if (!reusable) {
            error = snapshot_.cleanup == CleanupResult::Pending
                        ? "previous attempt is still awaiting cleanup"
                        : "session already open";
            return false;
        }
    }
    // An application-allocated id wins (one identity for commands, packets,
    // callbacks and evidence); otherwise take a process-wide id so a new
    // session can never repeat an identity the caller already froze.
    const uint64_t attempt = cfg_.attemptId != 0 ? cfg_.attemptId : allocateAttempt();
    snapshot_ = SessionSnapshot{};
    route_ = player::RoutePlan{};
    core_.reset();
    pipelineLoaded_ = false;
    inventory_.reset();
    chapters_.reset();
    openStartedNs_ = -1;
    terminalSnapshot_ = SessionSnapshot{};
    terminalStats_ = player::PipelineStats{};
    hasTerminalSample_ = false;
    audioSelection_ = player::AudioSelectionResult{};
    snapshot_.attempt = attempt;
    snapshot_.phase = SessionPhase::Opening;
    snapshot_.state = SessionState::Ready;
    request_ = request;
    requestedAudioStream_ = audioStreamIndex;
    directPlayControl_.reset();
    adaptiveControl_.reset();
    refillDeadlineActive_ = false;
    demandSampleValid_ = false;
    demandLastPositionNs_ = 0;
    demandLastBytesRead_ = 0;
    measuredDemandBytesPerSecond_ = 0.0;

    const media::DirectPlayBinding* directPlay =
        request.source.directPlay && request.source.directPlay->pinned()
            ? &*request.source.directPlay
            : nullptr;
    if (request.source.directPlay && directPlay == nullptr) {
        error = "STRICT_GRANT_INVALID_EXPECTATION: direct-play binding is incomplete";
        terminalFailure(error);
        return false;
    }
    if (directPlay != nullptr) {
        if (request.source.uri != directPlay->mediaUrl) {
            error = "STRICT_GRANT_MEDIA_URL_MISMATCH: playback URI is not the granted media URL";
            terminalFailure(error);
            return false;
        }
        DirectPlayEvidence& dp = snapshot_.directPlay;
        dp.active = true;
        dp.selected = true;
        dp.selection = directPlay->selection;
        dp.scopeKey = directPlay->scopeKey;
        dp.itemId = directPlay->itemId;
        dp.editionId = directPlay->editionId;
        dp.representationId = directPlay->representationId;
        dp.etagFingerprint = directPlay->etagFingerprint;
        dp.byteLength = directPlay->byteLength;
        dp.grantGeneration = directPlay->grantGeneration;
    }

    const MediaSource source = SourceResolver::probe(request.source.uri);
    if (!SourceResolver::supported(source.type)) {
        error = std::string("unsupported source type: ") + SourceResolver::typeName(source.type);
        terminalFailure(error);
        return false;
    }
    if (!source.available) {
        error = "source not available: " + source.uri;
        terminalFailure(error);
        return false;
    }
    if (!pipeline_) {
        error = "no pipeline";
        terminalFailure(error);
        return false;
    }
    // Admitted, not opened: the producer owns the network and the probe. Its
    // outcome (§Opened/Failed/Cancelled) is consumed in tick().
    key_ = player::AttemptKey{};
    key_.session = attempt;
    key_.segment = 1;
    bool admitted = false;
    if (directPlay != nullptr) {
        player::MediaOpenOptions openOptions;
        openOptions.rangePolicy = player::RangeAvio::RangePolicy::Strict;
        directPlayControl_ =
            std::make_shared<player::RangeAvio::DirectPlayTransportControl>();
        if (cfg_.onDirectPlayRenewalRequested) {
            const auto callback = cfg_.onDirectPlayRenewalRequested;
            directPlayControl_->setRenewalRequest(
                [callback](uint64_t renewalAttempt, uint64_t oldGeneration) {
                    callback(renewalAttempt, oldGeneration);
                });
        }
        player::RangeAvio::GrantExpectations expectations =
            player::grantExpectationsFromBinding(*directPlay, attempt, directPlayControl_);
        expectations.attempt = attempt;
        openOptions.grant = std::move(expectations);
        adaptiveControl_ =
            std::make_shared<player::RangeAvio::PlaybackTransportControl>();
        openOptions.transport.mode = cfg_.transportMode;
        openOptions.transport.control = adaptiveControl_;
        admitted = io_.openWithOptions(key_, source.uri, openOptions);
    } else {
        admitted = io_.open(key_, source.uri);
    }
    if (!admitted) {
        error = "media open was refused for this attempt";
        terminalFailure(error);
        return false;
    }
    ioOpen_ = true;
    return true;
}

void PlayerSession::pumpOpen(int64_t nowNs) {
    if (openStartedNs_ < 0) openStartedNs_ = nowNs;
    // Only the probe outcome belongs to this layer. Everything the producer
    // publishes after Opened fuels the core, so the loop stops there instead of
    // consuming evidence the core will never see again.
    while (!inventory_) {
        const std::optional<player::IoEvent> event = io_.pollControl();
        if (!event) break;
        if (event->key != key_) continue; // a superseded attempt's evidence
        switch (event->kind) {
            case player::IoEvent::Kind::Opened:
                inventory_ = event->inventory;
                if (snapshot_.directPlay.active) {
                    snapshot_.directPlay.bytesVerified =
                        inventory_ && inventory_->directPlayBytesVerified;
                    if (!snapshot_.directPlay.bytesVerified) {
                        snapshot_.directPlay.failureReason =
                            "STRICT_GRANT_RANGE_REFUSED: bytes were not validated against the "
                            "grant";
                        snapshot_.directPlay.reasonCode = "DIRECT_PLAY_BYTES_UNVERIFIED";
                        terminalFailure("DIRECT_PLAY_BYTES_UNVERIFIED: " + snapshot_.directPlay.failureReason);
                        return;
                    }
                }
                break;
            case player::IoEvent::Kind::Failed:
                if (snapshot_.directPlay.active) {
                    snapshot_.directPlay.failureReason = redactDirectPlayFailure(event->error);
                    snapshot_.directPlay.reasonCode = namedReasonCode(event->error);
                }
                terminalFailure("media open failed: " + event->error);
                return;
            case player::IoEvent::Kind::Cancelled:
                // Cancellation is an explicit outcome, never a natural end.
                terminal("media open cancelled", SessionOutcome::Cancelled);
                return;
            case player::IoEvent::Kind::Closed:
                terminalFailure("media closed while opening");
                return;
            default:
                // Prepared/SeekCompleted/EndOfInput cannot precede Opened.
                break;
        }
    }
    if (!inventory_) {
        if (nowNs - openStartedNs_ > cfg_.openTimeoutNs) {
            terminalFailure("media open timed out (no probe inventory)");
        }
        return;
    }

    // The plan is decided from the immutable inventory before any pipeline
    // call, so a disposition is reported without having started anything.
    // The chapter list is derived from that same inventory exactly once: every
    // later query reads this object.
    chapters_ = std::make_shared<const player::ChapterNavigation>(inventory_->chapters,
                                                                  inventory_->durationNs);
    route_ = player::planPlaybackRoute(inventory_->streams, inventory_->durationNs,
                                       requestedAudioStream_);
    snapshot_.dispositionKnown = true;
    publishRoute();
    if (route_.disposition == player::RouteDisposition::Unsupported) {
        terminalFailure(route_.error.empty() ? "route is not playable" : route_.error);
        return;
    }
    if (cfg_.awaitStartDecision) {
        // Nothing is started (and nothing is fed) until the caller decides: the
        // route's own error is published while an audio choice is still owed.
        snapshot_.phase = SessionPhase::AwaitingStartDecision;
        snapshot_.error = route_.error;
        return;
    }
    if (route_.disposition == player::RouteDisposition::AudioChoiceRequired) {
        // The resource stays open: a choice resolves this attempt without a
        // second open and without starting the pipeline.
        snapshot_.phase = SessionPhase::ChoosingAudio;
        snapshot_.error = route_.error;
        return;
    }
    std::string error;
    if (!startCore(requestedAudioStream_, request_.startPositionNs, error)) snapshot_.error = error;
}

bool PlayerSession::startCore(int audioStreamIndex, int64_t startNs, std::string& error) {
    snapshot_.phase = SessionPhase::Preparing;
    player::CoreConfig coreCfg;
    coreCfg.feed = cfg_.feed;
    core_ = std::make_unique<player::PlaybackCore>(io_, key_, inventory_, *pipeline_, coreCfg);
    player::PlaybackCore::StartSpec spec;
    spec.startNs = startNs;
    spec.windowId = request_.windowId;
    spec.audioStreamIndex = audioStreamIndex;
    if (!core_->start(spec, error)) {
        // The failure may follow a successful Load (e.g. refused HDR
        // signalling): a loaded pipeline is a cleanup that is owed.
        pipelineLoaded_ = pipeline_->stats().loaded;
        snapshot_.cleanup = pipelineLoaded_ ? CleanupResult::Pending : CleanupResult::NotRequired;
        core_.reset();
        terminalFailure(error);
        return false;
    }
    pipelineLoaded_ = true;
    route_ = core_->route();
    audioSelection_ = core_->audioSelection();
    snapshot_.requestedPositionNs = spec.startNs;
    publish();
    return true;
}

bool PlayerSession::chooseAudio(int streamIndex) {
    if (snapshot_.phase != SessionPhase::ChoosingAudio || !inventory_) {
        // Not an audio-choice decision: never a silent reopen.
        return false;
    }
    const player::RoutePlan plan = player::planPlaybackRoute(inventory_->streams,
                                                             inventory_->durationNs, streamIndex);
    if (!plan.playable()) {
        // Stay in ChoosingAudio: the viewer can pick another candidate.
        snapshot_.error = plan.error.empty() ? "chosen audio track has no route" : plan.error;
        return false;
    }
    route_ = plan;
    snapshot_.error.clear();
    std::string error;
    if (!startCore(streamIndex, request_.startPositionNs, error)) {
        snapshot_.error = error;
        return false;
    }
    return true;
}

bool PlayerSession::continueOpen(int64_t startNs, int audioIndex) {
    if (snapshot_.phase != SessionPhase::AwaitingStartDecision || !inventory_) return false;
    player::RoutePlan plan = route_;
    if (audioIndex >= 0)
        plan = player::planPlaybackRoute(inventory_->streams, inventory_->durationNs, audioIndex);
    if (!plan.playable()) {
        // Stay at the decision point: another audio track can still be chosen.
        snapshot_.error = plan.error.empty() ? "chosen audio track has no route" : plan.error;
        return false;
    }
    if (startNs < 0) startNs = 0;
    route_ = plan;
    snapshot_.error.clear();
    std::string error;
    if (!startCore(plan.audio.streamIndex, startNs, error)) {
        snapshot_.error = error;
        return false;
    }
    return true;
}

bool PlayerSession::seekChapter(int index) {
    if (!chapters_) return false;
    const int64_t target = chapters_->jumpTarget(index);
    if (target < 0) return false; // not a chapter: never a seek to 0
    return seekToNs(target);
}

bool PlayerSession::play() {
    if (snapshot_.phase != SessionPhase::Paused) return false;
    std::string error;
    if (!core_ || !core_->resume(error)) {
        snapshot_.error = error;
        return false;
    }
    publish();
    return true;
}

bool PlayerSession::pause() {
    if (snapshot_.phase != SessionPhase::Playing || !core_) return false;
    std::string error;
    if (!core_->pause(error)) {
        snapshot_.error = error;
        return false;
    }
    publish();
    return true;
}

bool PlayerSession::seekToNs(int64_t targetNs) {
    if (snapshot_.phase != SessionPhase::Playing && snapshot_.phase != SessionPhase::Paused &&
        snapshot_.phase != SessionPhase::Seeking) {
        return false;
    }
    if (!core_) return false;
    std::string error;
    if (!core_->seek(targetNs, error)) {
        snapshot_.error = error;
        publish();
        return false;
    }
    // The cue on screen belongs to the picture the attempt just left: the pixels
    // go away on this call, not on the next composed frame.
    withdrawSubtitleOverlay();
    // The seek is a new segment of the same session: the close this attempt
    // still owes is requested and awaited with the key the core now posts.
    key_ = core_->attemptKey();
    publish();
    return true;
}

bool PlayerSession::selectSubtitle(int streamIndex) {
    player::SelectionResult result;
    result.requested = streamIndex;
    if (!inventory_ || !ioOpen_) {
        result.applied = subtitleSelection_.applied;
        result.appliedKnown = subtitleSelection_.appliedKnown;
        result.revision = subtitleSelection_.revision;
        result.error = "no media is open for a subtitle selection";
        subtitleSelection_ = result;
        return false;
    }
    const player::StreamInfo* stream = nullptr;
    for (const player::StreamInfo& info : inventory_->streams)
        if (info.index == streamIndex) stream = &info;
    if (!stream) {
        // The previous selection stays applied: a refused request never becomes
        // an unobserved "off".
        result.applied = subtitleSelection_.applied;
        result.appliedKnown = subtitleSelection_.appliedKnown;
        result.revision = subtitleSelection_.revision;
        result.error = "stream " + std::to_string(streamIndex) + " is not in the open media";
        subtitleSelection_ = result;
        return false;
    }
    if (!subtitle_) {
        player::SubtitleService::Config config;
        // The canvas is the display surface (libass positions cues, scales fonts
        // and applies margins against it); the routed video is what an unknown
        // display falls back to, published as a degradation reason.
        config.displayWidth = cfg_.displayWidth;
        config.displayHeight = cfg_.displayHeight;
        config.videoWidth = route_.width;
        config.videoHeight = route_.height;
        config.defaultFontPath = cfg_.subtitleFontPath;
        subtitle_ = std::make_unique<player::SubtitleService>(io_, config);
        for (const player::FontAttachment& att : inventory_->fontAttachments) {
            player::SubtitleError fontErr = player::SubtitleError::None;
            subtitle_->addFont(att.name, att.data, fontErr);
        }
    }
    subtitle_->setControls(subtitleControls_);
    const bool selected = subtitle_->select(key_, *stream, result);
    subtitleSelection_ = result;
    syncSubtitles();
    return selected;
}

bool PlayerSession::setSubtitleControls(const player::SubtitleControls& controls) {
    player::SubtitleControls normalized = controls;
    normalized.normalize();
    subtitleControls_ = normalized;
    if (!subtitle_) return true;
    const bool admitted = subtitle_->setControls(normalized);
    syncSubtitles();
    return admitted;
}

bool PlayerSession::subtitleStyleSupported() const {
    return subtitle_ ? subtitle_->state().styleControlsSupported : false;
}

std::string PlayerSession::subtitleStyleReason() const {
    if (!subtitle_) return "No subtitle track selected";
    return subtitle_->state().styleControlsReason;
}

bool PlayerSession::disableSubtitles() {
    if (!subtitle_ || !ioOpen_) {
        subtitleSelection_ = player::SelectionResult{};
        subtitleSelection_.requested = -1;
        subtitleSelection_.applied = -1;
        subtitleSelection_.appliedKnown = ioOpen_;
        return true;
    }
    player::SelectionResult result;
    const bool disabled = subtitle_->disable(key_, result);
    subtitleSelection_ = result;
    if (disabled) subtitleSelection_.appliedKnown = true;
    // Off is admitted, so the picture goes away here: the cleared frame the
    // service published is handed to the display on this call.
    pumpSubtitleOverlay();
    snapshot_.subtitles = subtitle_->state();
    return disabled;
}

bool PlayerSession::selectAudio(int streamIndex) {
    if (!core_ || !inventory_ || !ioOpen_) {
        // Nothing is decoding, so nothing can be switched: refuse instead of
        // turning the request into an unobserved selection.
        player::AudioSelectionResult result;
        result.requestedIndex = streamIndex;
        result.activeIndex = audioSelection_.activeIndex;
        result.state = player::AudioSelectionState::Refused;
        result.reason = "no playback to switch audio in";
        audioSelection_ = result;
        return false;
    }
    std::string error;
    const bool admitted = core_->selectAudio(streamIndex, error);
    audioSelection_ = core_->audioSelection();
    if (!admitted) {
        publish();
        // A request refused while another transaction is in flight leaves that
        // transaction's published result alone, so its reason is named here: the
        // viewer is told why this choice was not taken.
        if (audioSelection_.reason.empty()) audioSelection_.reason = error;
        return false;
    }
    // The transaction advanced the attempt's identity: the close this session
    // still owes is requested with the key the core now posts.
    key_ = core_->attemptKey();
    publish();
    return true;
}

player::SubtitleClockSample PlayerSession::subtitleClock() const {
    player::SubtitleClockSample sample;
    // Only a presentation of the current segment is a clock; after a seek the
    // retained sample belongs to the segment the attempt already left.
    sample.hasPresentation = snapshot_.hasPosition && snapshot_.positionVerified;
    sample.presentationNs = snapshot_.positionNs;
    sample.playing = snapshot_.phase == SessionPhase::Playing;
    return sample;
}

player::SubtitleService::State PlayerSession::subtitleState() const {
    if (!subtitle_) return {};
    return subtitle_->state();
}

std::string PlayerSession::subtitleStateJson() const {
    return player::subtitleStateJson(subtitleState());
}

void PlayerSession::syncSubtitles() {
    if (!subtitle_) return;
    subtitle_->setClock(subtitleClock());
    // The overlay is handed to the display owner first: `visible` is only
    // published for a picture that display took, so the state read below cannot
    // claim pixels nobody received.
    pumpSubtitleOverlay();
    player::SelectionResult observed = subtitleSelection_;
    const player::SubtitleService::State state = subtitle_->state();
    observed.applied = state.selected;
    // A successful explicit Off is a known selection, distinct from a
    // session that has never been asked to configure subtitles.
    observed.appliedKnown = state.selected >= 0 ||
                            (observed.requested < 0 && observed.appliedKnown &&
                             observed.error.empty());
    observed.revision = state.revision;
    subtitleSelection_ = observed;
    snapshot_.subtitles = state;
}

void PlayerSession::setSubtitleOverlaySink(
    std::function<void(const player::SubtitleFrame&)> sink) {
    subtitleOverlaySink_ = std::move(sink);
}

void PlayerSession::withdrawSubtitleOverlay() {
    if (!subtitle_) return;
    subtitle_->withdraw();
    pumpSubtitleOverlay();
}

void PlayerSession::pumpSubtitleOverlay() {
    if (!subtitle_ || !subtitleOverlaySink_) return;
    // takeFrame answers only for a new render serial, so one composed overlay is
    // one submission and a frozen (paused) overlay is not re-submitted at all.
    player::SubtitleFrame frame;
    if (!subtitle_->takeFrame(frame)) return;
    subtitleOverlaySink_(frame);
    // The display owner accepted these pixels for drawing: only now is the
    // overlay visible, and the serial it took is what /state can be held to.
    subtitle_->present(frame.renderSerial);
}

player::PipelineStats PlayerSession::pipelineStats() const {    if (core_) return core_->pipelineStats();
    // After teardown the core is gone: the retained sample is the last real
    // adapter evidence. The adapter itself outlives the core, so it is the
    // fallback when a stop path did not record a sample.
    if (hasTerminalSample_) return terminalStats_;
    return pipeline_ ? pipeline_->stats() : player::PipelineStats{};
}

bool PlayerSession::tick(int64_t nowNs) {
    // Nothing advances an attempt whose teardown is running on its own thread:
    // this thread must not read state that the teardown owns now.
    if (teardown_.started) return false;
    if (snapshot_.phase == SessionPhase::Opening) {
        pumpOpen(nowNs);
        publish();
        if (snapshot_.phase == SessionPhase::Terminal) {
            syncSubtitles();
            return false;
        }
    }
    if (!core_) {
        publish();
        syncSubtitles();
        return snapshot_.phase == SessionPhase::Playing;
    }
    core_->tick(nowNs);
    publish();
    syncSubtitles();
    return snapshot_.phase == SessionPhase::Playing;
}

bool PlayerSession::beginStop(SessionOutcome reason) {
    if (snapshot_.phase == SessionPhase::Idle) {
        snapshot_.phase = SessionPhase::Terminal;
        snapshot_.outcome = reason;
        snapshot_.state = reason == SessionOutcome::Failed ? SessionState::Failed
                                                           : SessionState::Stopped;
        snapshot_.cleanup = CleanupResult::NotRequired;
        teardown_.reset();
        teardown_.started = true;
        teardown_.succeeded = true;
        teardown_.completed = true;
        return true;
    }
    // The teardown of this attempt has already been started or resolved: a
    // repeat reports it, it never runs a second Unload (the adapter forbids a
    // second Unload and a failed one stays failed).
    if (teardown_.started) return false;
    // The playback outcome is what was observed; `reason` only names a
    // teardown that started before any completion, failure or cancellation
    // was seen.
    if (snapshot_.outcome == SessionOutcome::None) snapshot_.outcome = reason;
    snapshot_.phase = SessionPhase::Unloading;
    snapshot_.cleanup = CleanupResult::Pending;
    // The pixels go first, on the frame thread that owns the display: the
    // display must not keep a cue of a session that is ending.
    withdrawSubtitleOverlay();
    teardown_.reset();
    teardown_.started = true;
    // The attempt's own thread owns the blocking part (subtitle worker join,
    // bounded media close, pipeline unload), so this returns immediately even
    // when the source never answers.
    teardownThread_ = std::thread([this] { runTeardown(); });
    return true;
}

void PlayerSession::runTeardown() {
    const auto began = std::chrono::steady_clock::now();
    // LIFETIME: stop admission, wake and JOIN the subtitle worker here, before
    // the media attempt it reads from is torn down below. Nothing else may be
    // running when the producer is closed, so the join happens first.
    if (subtitle_) subtitle_->stop();

    std::string unloadError;
    bool mediaClosed = true;
    bool unloaded = true;
    if (core_) {
        // The core owns the started attempt's media teardown.
        unloaded = core_->stop(unloadError);
    } else {
        if (ioOpen_) {
            io_.cancel(key_);
            io_.close(key_);
            mediaClosed = player::waitMediaClosed(io_, key_, std::chrono::milliseconds(1500));
        }
        if (pipelineLoaded_ && pipeline_)
            unloaded = pipeline_->unload(kTeardownTimeoutMs, unloadError);
    }
    // Take the final adapter sample while the adapter is still owned, and only
    // after teardown resolved: the core is about to be gone, and a
    // default-constructed sample would publish fabricated zeros as evidence.
    if (pipeline_) {
        terminalStats_ = pipeline_->stats();
        hasTerminalSample_ = true;
    }
    const bool cleaned = mediaClosed && unloaded;
    // A close that was never acknowledged is a teardown failure of its own and
    // needs its own reason; the unload error may be empty in that case.
    if (!cleaned && unloadError.empty()) unloadError = "media close was not acknowledged";
    teardown_.succeeded = cleaned;
    teardown_.error = cleaned ? std::string() : unloadError;
    teardown_.durationUs =
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() -
                                                             began)
            .count();
    // Published last: whoever sees the completion sees the measured result.
    teardown_.completed = true;
}

bool PlayerSession::finishStop(std::string& cleanupError) {
    if (!teardown_.started || !teardown_.completed.load()) return false;
    if (teardownThread_.joinable()) teardownThread_.join();
    // The attempt is gone: its core and the producer attempt it owned are
    // released here, on the frame thread, after the teardown proved them.
    core_.reset();
    ioOpen_ = false;
    pipelineLoaded_ = false;
    const bool cleaned = teardown_.succeeded;
    // An attempt that never owned a resource (a stop before anything opened)
    // owes no cleanup and keeps saying so.
    const bool owed = snapshot_.cleanup != CleanupResult::NotRequired;
    snapshot_.phase = SessionPhase::Terminal;
    snapshot_.cleanup = !cleaned ? CleanupResult::Failed
                        : owed  ? CleanupResult::Succeeded
                                : CleanupResult::NotRequired;
    snapshot_.cleanupError = cleaned ? std::string() : teardown_.error;
    cleanupError = snapshot_.cleanupError;
    snapshot_.state = snapshot_.outcome == SessionOutcome::Failed ? SessionState::Failed
                                                                 : SessionState::Stopped;
    // The published terminal snapshot survives the destroyed core: the playback
    // outcome and the cleanup result stay independent fields.
    terminalSnapshot_ = snapshot_;
    return cleaned;
}

bool PlayerSession::stop(std::string& cleanupError, SessionOutcome reason) {
    // A teardown that is already running is awaited here, not restarted, and a
    // failed one stays failed (its Unload already reached the ABI once).
    if (!teardown_.started) beginStop(reason);
    if (teardownThread_.joinable()) teardownThread_.join();
    return finishStop(cleanupError);
}

} // namespace media
