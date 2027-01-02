#include "platform/crash_handler.hpp"
#include "platform/application.hpp"

#include <algorithm>
#include <limits>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <utility>

#include <nlohmann/json.hpp>

#include "media/redact.hpp"
#include "media/sources_model.hpp"
#include "platform/diagnostics.hpp"
#include "platform/playback_evidence.hpp"
#include "ui/layout.hpp"
#include "ui/text_engine.hpp"
#include "ui/theme.hpp"

namespace platform {

const char* playbackNoticeKindName(PlaybackNoticeKind kind) noexcept {
    switch (kind) {
        case PlaybackNoticeKind::Info: return "info";
        case PlaybackNoticeKind::Success: return "success";
        case PlaybackNoticeKind::Refusal: return "refusal";
        case PlaybackNoticeKind::Persistent: return "persistent";
    }
    return "info";
}

const char* playbackNoticeReasonCode(PlaybackNoticeReason reason) noexcept {
    switch (reason) {
        case PlaybackNoticeReason::None: return "none";
        case PlaybackNoticeReason::AudioSwitching: return "audio_switching";
        case PlaybackNoticeReason::AudioSwitched: return "audio_switched";
        case PlaybackNoticeReason::AudioRefused: return "audio_refused";
        case PlaybackNoticeReason::AudioRestoring: return "audio_restoring";
        case PlaybackNoticeReason::AudioSwitchFailed: return "audio_switch_failed";
        case PlaybackNoticeReason::AudioRestoreUnproven: return "audio_restore_unproven";
        case PlaybackNoticeReason::UnsupportedAudio: return "unsupported_audio";
        case PlaybackNoticeReason::SubtitleRefused: return "subtitle_refused";
        case PlaybackNoticeReason::SubtitlesApplied: return "subtitles_applied";
        case PlaybackNoticeReason::SubtitlesOff: return "subtitles_off";
        case PlaybackNoticeReason::SeekRefused: return "seek_refused";
        case PlaybackNoticeReason::ChapterSeekRefused: return "chapter_seek_refused";
        case PlaybackNoticeReason::PauseRefused: return "pause_refused";
        case PlaybackNoticeReason::ResumeRefused: return "resume_refused";
        case PlaybackNoticeReason::LinkExpired: return "link_expired";
        case PlaybackNoticeReason::BufferingTimeout: return "buffering_timeout";
        case PlaybackNoticeReason::OperationRefused: return "operation_refused";
        case PlaybackNoticeReason::PreferenceRestored: return "preference_restored";
        case PlaybackNoticeReason::DolbyVisionProfile7Unverified:
            return "dolby_vision_profile7_unverified";
        case PlaybackNoticeReason::RefillTimeout: return "REFILL_TIMEOUT";
        case PlaybackNoticeReason::DirectPlayUnavailable: return "DIRECT_PLAY_UNAVAILABLE";
    }
    return "none";
}

namespace {

const char* const kOpening = "Opening ";
// Top-centre band by default: the transport panel sits at the bottom and
// forced subtitles are normally bottom-anchored, so the notice stays clear of
// both without consulting a subtitle rect. No subtitle rect reaches this
// layer today; if a forced subtitle occupies this band, it is the one place
// the default could overlap.
constexpr int kNoticeWidth = 1200;
constexpr int kNoticeHeight = 78;
constexpr int kNoticeTop = 126;
constexpr int kNoticePadding = 16;
constexpr int kNoticeGap = 4;
constexpr int kNoticeActionHeight = 32;
constexpr std::string_view kNoticeRootId = "playback-notice-root";
constexpr std::string_view kNoticePanelId = "playback-notice-panel";
constexpr std::string_view kNoticeTextId = "playback-notice";
constexpr std::string_view kNoticeReasonId = "playback-notice-reason";
constexpr std::string_view kNoticeActionsId = "playback-notice-actions";
constexpr std::string_view kUpNextRootId = "up-next-root";
constexpr std::string_view kUpNextCardId = "up-next-card";
constexpr std::string_view kUpNextPlayId = "up-next-play";
constexpr std::string_view kUpNextDismissId = "up-next-dismiss";
constexpr int kUpNextWidth = 500;
constexpr int kUpNextHeight = 196;
constexpr int kUpNextMarginX = 64;
constexpr int kUpNextMarginBottom = 64;
constexpr std::string_view kSkipSegmentRootId = "skip-segment-root";
constexpr std::string_view kSkipSegmentBtnId = "skip-segment-button";
constexpr int kSkipSegmentWidth = 228;
constexpr int kSkipSegmentHeight = 56;

std::int64_t frameTimeMs(ui::FrameTime now) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
}

int noticeRank(PlaybackNoticeKind kind) {
    switch (kind) {
        case PlaybackNoticeKind::Info: return 0;
        case PlaybackNoticeKind::Success: return 1;
        case PlaybackNoticeKind::Refusal: return 2;
        case PlaybackNoticeKind::Persistent: return 3;
    }
    return 0;
}

bool mentions(const std::string& lower, const char* needle) {
    return lower.find(needle) != std::string::npos;
}

PlaybackNoticeReason classifyCommon(const PlaybackNoticeReason fallback, const std::string& error) {
    std::string lower = error;
    for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (mentions(lower, "buffering timed out")) return PlaybackNoticeReason::RefillTimeout;
    if (mentions(lower, "expired") || mentions(lower, "unauthorized") ||
        mentions(lower, "forbidden") || mentions(lower, "403") || mentions(lower, "401"))
        return PlaybackNoticeReason::LinkExpired;
    return fallback;
}

PlaybackNoticeReason classifyAudioRefusal(const std::string& error) {
    const PlaybackNoticeReason common = classifyCommon(PlaybackNoticeReason::AudioRefused, error);
    if (common != PlaybackNoticeReason::AudioRefused) return common;
    std::string lower = error;
    for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (mentions(lower, "not supported") || mentions(lower, "unsupported") ||
        mentions(lower, "no route") || mentions(lower, "no starfish codec") ||
        mentions(lower, "no decoder"))
        return PlaybackNoticeReason::UnsupportedAudio;
    return PlaybackNoticeReason::AudioRefused;
}

// One refusal line: what was refused plus the session's own reason, so the
// viewer is told why the track that keeps playing is the previous one.
std::string choiceRefused(const char* what, const std::string& reason) {
    return reason.empty() ? std::string(what) + " refused"
                          : std::string(what) + " refused: " + reason;
}

// An explicit opt-in environment flag (off by default), matching the other
// developer switches: truthy unless absent, empty or an explicit off token.
bool devFlagEnabled(const char* name) {
    const char* raw = std::getenv(name);
    if (!raw || !*raw) return false;
    std::string value(raw);
    for (char& c : value) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return value != "0" && value != "off" && value != "false";
}

constexpr std::string_view kPreferenceOperation = "track.preference";

std::string normalizedTrackToken(std::string_view value) {
    std::size_t begin = 0;
    std::size_t end = value.size();
    while (begin < end && std::isspace(static_cast<unsigned char>(value[begin]))) ++begin;
    while (end > begin && std::isspace(static_cast<unsigned char>(value[end - 1]))) --end;
    std::string out;
    out.reserve(end - begin);
    for (std::size_t i = begin; i < end; ++i)
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(value[i]))));
    return out;
}

std::string effectiveTrackLanguage(const player::StreamInfo& stream) {
    const std::string lang = normalizedTrackToken(stream.language);
    if (!lang.empty() && lang != "und" && lang != "unknown") {
        if (lang == "en") return "eng";
        if (lang == "ja" || lang == "jp") return "jpn";
        if (lang == "es") return "spa";
        if (lang == "fr") return "fra";
        if (lang == "de") return "deu";
        if (lang == "hi") return "hin";
        if (lang == "ko") return "kor";
        if (lang == "zh") return "zho";
        if (lang == "it") return "ita";
        if (lang == "pt") return "por";
        if (lang == "ru") return "rus";
        return lang;
    }
    const std::string title = normalizedTrackToken(stream.title);
    if (title.find("english") != std::string::npos || title == "en" || title == "eng")
        return "eng";
    if (title.find("japanese") != std::string::npos || title == "ja" || title == "jpn")
        return "jpn";
    if (title.find("spanish") != std::string::npos || title == "es" || title == "spa")
        return "spa";
    if (title.find("french") != std::string::npos || title == "fr" || title == "fra")
        return "fra";
    if (title.find("german") != std::string::npos || title == "de" || title == "deu")
        return "deu";
    if (title.find("hindi") != std::string::npos || title == "hi" || title == "hin")
        return "hin";
    return {};
}

struct CandidateTrack {
    const player::StreamInfo* stream = nullptr;
    std::size_t position = 0;
    std::string stableId;
    std::string layout;
};

std::string alignedProbeValue(const std::vector<std::string>& values, std::size_t position) {
    return position < values.size() ? values[position] : std::string();
}

std::vector<CandidateTrack> candidatesFor(const ProbeFacts& probe, player::StreamKind kind) {
    std::vector<CandidateTrack> out;
    for (std::size_t i = 0; i < probe.streams.size(); ++i) {
        const player::StreamInfo& stream = probe.streams[i];
        if (stream.kind != kind) continue;
        CandidateTrack candidate;
        candidate.stream = &stream;
        candidate.position = i;
        candidate.stableId = alignedProbeValue(probe.stableTrackIds, i);
        candidate.layout = alignedProbeValue(probe.channelLayouts, i);
        out.push_back(std::move(candidate));
    }
    return out;
}

bool fingerprintCompatible(const media::TrackPreference& saved, const CandidateTrack& candidate) {
    const auto sameWhenKnown = [](const std::string& savedValue, const std::string& currentValue) {
        if (savedValue.empty()) return true; // unknown when saved: not part of the fingerprint
        return normalizedTrackToken(savedValue) == normalizedTrackToken(currentValue);
    };
    return sameWhenKnown(saved.language, candidate.stream->language) &&
           sameWhenKnown(saved.codec, candidate.stream->codecName) &&
           sameWhenKnown(saved.channelLayout, candidate.layout);
}

struct PreferenceMatch {
    enum class Outcome { Unique, Missing, Ambiguous };
    Outcome outcome = Outcome::Missing;
    const player::StreamInfo* stream = nullptr;
    std::string reason;
};

PreferenceMatch matchSavedPreference(const ProbeFacts& probe, const media::TrackPreference& saved,
                                     player::StreamKind kind) {
    PreferenceMatch out;
    // Explicit subtitle Off is one saved choice for this edition, not a stream.
    if (saved.explicitOff) {
        out.outcome = PreferenceMatch::Outcome::Unique;
        out.reason = "explicit-off";
        return out;
    }
    const std::vector<CandidateTrack> candidates = candidatesFor(probe, kind);
    if (!saved.stableTrackId.empty()) {
        bool probeHasStableIds = false;
        for (const CandidateTrack& candidate : candidates)
            if (!candidate.stableId.empty()) probeHasStableIds = true;
        if (probeHasStableIds) {
            std::vector<const CandidateTrack*> matches;
            for (const CandidateTrack& candidate : candidates)
                if (!candidate.stableId.empty() && candidate.stableId == saved.stableTrackId)
                    matches.push_back(&candidate);
            if (matches.size() == 1) {
                out.outcome = PreferenceMatch::Outcome::Unique;
                out.stream = matches.front()->stream;
                out.reason = "unique-stable-id";
                return out;
            }
            if (matches.size() > 1) {
                out.outcome = PreferenceMatch::Outcome::Ambiguous;
                out.reason = "ambiguous-stable-id";
                return out;
            }
            out.reason = "track-missing";
            return out;
        }
    }
    // Without a stable id (or a probe that supplies none), only a unique
    // compatible fingerprint is allowed; ambiguity is never broken by a guess.
    if (saved.language.empty() && saved.codec.empty() && saved.channelLayout.empty()) {
        out.reason = "track-missing";
        return out;
    }
    std::vector<const CandidateTrack*> matches;
    for (const CandidateTrack& candidate : candidates)
        if (fingerprintCompatible(saved, candidate)) matches.push_back(&candidate);
    if (matches.size() == 1) {
        out.outcome = PreferenceMatch::Outcome::Unique;
        out.stream = matches.front()->stream;
        out.reason = "unique-fingerprint";
        return out;
    }
    if (matches.size() > 1) {
        out.outcome = PreferenceMatch::Outcome::Ambiguous;
        out.reason = "ambiguous-fingerprint";
        return out;
    }
    out.reason = "track-missing";
    return out;
}

// Series-scoped fallback matcher (e.g. carrying English audio/subtitles from S3E18
// to S3E19 even when codec, channel layout, or stable track id differ).
PreferenceMatch matchSeriesLanguagePreference(const ProbeFacts& probe,
                                              const media::TrackPreference& saved,
                                              player::StreamKind kind) {
    PreferenceMatch out;
    if (saved.explicitOff) {
        out.outcome = PreferenceMatch::Outcome::Unique;
        out.reason = "series-explicit-off";
        return out;
    }
    const std::string targetLang = normalizedTrackToken(saved.language);
    if (targetLang.empty()) {
        out.reason = "track-missing";
        return out;
    }
    const std::vector<CandidateTrack> candidates = candidatesFor(probe, kind);
    const CandidateTrack* best = nullptr;
    int bestScore = -1;
    for (const CandidateTrack& candidate : candidates) {
        if (effectiveTrackLanguage(*candidate.stream) != targetLang) continue;
        // Prefer normal default tracks over commentary / SDH / forced variants.
        int score = 0;
        if (!candidate.stream->commentary &&
            candidate.stream->role != player::StreamRole::Commentary)
            score += 4;
        if (!candidate.stream->hearingImpaired) score += 2;
        if (!candidate.stream->forced) score += 1;
        if (candidate.stream->defaultTrack) score += 1;
        if (score > bestScore) {
            bestScore = score;
            best = &candidate;
        }
    }
    if (best) {
        out.outcome = PreferenceMatch::Outcome::Unique;
        out.stream = best->stream;
        out.reason = "series-language";
        return out;
    }
    out.reason = "track-missing";
    return out;
}

bool candidateForStreamIndex(const ProbeFacts& probe, player::StreamKind kind, int streamIndex,
                             CandidateTrack& out) {
    for (const CandidateTrack& candidate : candidatesFor(probe, kind)) {
        if (candidate.stream->index != streamIndex) continue;
        out = candidate;
        return true;
    }
    return false;
}

media::TrackPreference makeStreamPreference(const ProbeFacts& probe,
                                            const std::string& profileScope,
                                            const std::string& sourceId,
                                            const std::string& mediaId,
                                            media::IdentityStrength strength,
                                            media::TrackKind kind, const CandidateTrack& candidate,
                                            uint64_t selectionRevision) {
    media::TrackPreference preference;
    preference.profileScope =
        profileScope.empty() ? std::string(media::kLocalProfileScope) : profileScope;
    preference.mediaId = mediaId;
    preference.sourceId = sourceId;
    preference.identityStrength = strength;
    preference.kind = kind;
    preference.stableTrackId = candidate.stableId;
    preference.language = effectiveTrackLanguage(*candidate.stream);
    preference.codec = normalizedTrackToken(candidate.stream->codecName);
    preference.channelLayout = normalizedTrackToken(candidate.layout);
    preference.titleHint = candidate.stream->title;
    preference.explicitOff = false;
    preference.selectionRevision = selectionRevision;
    return preference;
}

media::TrackPreference makeSubtitleOffPreference(const std::string& profileScope,
                                                 const std::string& sourceId,
                                                 const std::string& mediaId,
                                                 media::IdentityStrength strength,
                                                 uint64_t selectionRevision) {
    media::TrackPreference preference;
    preference.profileScope =
        profileScope.empty() ? std::string(media::kLocalProfileScope) : profileScope;
    preference.mediaId = mediaId;
    preference.sourceId = sourceId;
    preference.identityStrength = strength;
    preference.kind = media::TrackKind::Subtitle;
    preference.explicitOff = true;
    preference.selectionRevision = selectionRevision;
    return preference;
}

nlohmann::json preferenceNode(const PreferenceEvidence& e) {
    return {{"restored", e.restored ? nlohmann::json(*e.restored) : nlohmann::json(nullptr)},
            {"reason", e.reason ? nlohmann::json(*e.reason) : nlohmann::json(nullptr)},
            {"sourceId", e.sourceId ? nlohmann::json(*e.sourceId) : nlohmann::json(nullptr)},
            {"kind", e.kind ? nlohmann::json(*e.kind) : nlohmann::json(nullptr)},
            {"stableTrackId",
             e.stableTrackId ? nlohmann::json(*e.stableTrackId) : nlohmann::json(nullptr)},
            {"explicitOff",
             e.explicitOff ? nlohmann::json(*e.explicitOff) : nlohmann::json(nullptr)},
            {"applied", e.applied ? nlohmann::json(*e.applied) : nlohmann::json(nullptr)}};
}

nlohmann::json preferenceEvidenceNode(const PreferenceEvidence& audio,
                                      const PreferenceEvidence& subtitle) {
    // Top-level fields follow the preference that was actually restored, then
    // the one with a concrete unresolved reason, and finally audio so a run
    // that has evaluated nothing still publishes explicit nulls.
    const PreferenceEvidence* primary = &audio;
    if (audio.restored != std::optional<bool>(true) &&
        subtitle.restored == std::optional<bool>(true))
        primary = &subtitle;
    else if (audio.restored != std::optional<bool>(true) &&
             subtitle.restored != std::optional<bool>(true) && subtitle.reason &&
             (!audio.reason || *audio.reason == "no-preference"))
        primary = &subtitle;
    nlohmann::json node = preferenceNode(*primary);
    node["audio"] = preferenceNode(audio);
    node["subtitle"] = preferenceNode(subtitle);
    return node;
}

std::string withPreferenceEvidence(const std::string& playerJson,
                                   const PreferenceEvidence& audio,
                                   const PreferenceEvidence& subtitle) {
    nlohmann::json parsed = nlohmann::json::parse(playerJson, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object()) parsed = nlohmann::json::object();
    if (!parsed.contains("tracks") || !parsed["tracks"].is_object())
        parsed["tracks"] = nlohmann::json::object();
    parsed["tracks"]["preference"] = preferenceEvidenceNode(audio, subtitle);
    return parsed.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

} // namespace

bool Application::shouldOfferResume(media::IdentityStrength identityStrength, bool watched,
                                    std::int64_t positionNs) {
    // A watched item has no resume point, and an identity nothing was observed
    // for is never resumed against. A weak identity is offered as an explicitly
    // uncertain question; it is never presented as verified.
    return identityStrength != media::IdentityStrength::Unknown && !watched &&
           positionNs >= kResumeOfferMinNs;
}

bool Application::shouldRetireProgress(std::int64_t positionNs, std::int64_t durationNs,
                                       bool naturalEnd,
                                       std::optional<std::int64_t> effectiveEndNs) {
    if (effectiveEndNs.has_value() && *effectiveEndNs > 0) {
        if (positionNs >= *effectiveEndNs) return true;
        if (naturalEnd && (durationNs <= 0 || positionNs >= *effectiveEndNs)) return true;
    }
    if (durationNs <= 0) return naturalEnd;
    // A truncated file can end cleanly at the demuxer. Require the final
    // presentation to corroborate EOF when the container declares a duration.
    const auto allowance = durationNs / 100 * (100 - kResumeRetirePercent) +
                           durationNs % 100 * (100 - kResumeRetirePercent) / 100;
    return positionNs >= durationNs - allowance;
}

std::string Application::audioRefusalText(
    std::string_view error, const std::vector<player::AudioCandidate>& audio) {
    if (audio.empty()) return std::string(error);
    if (error.find("no channels or frequency") != std::string_view::npos)
        return "The audio track is missing its channel count or sample rate";
    for (const player::AudioCandidate& candidate : audio)
        if (candidate.supported) return std::string(error);
    // Every track the file carries was refused by the route: the viewer is told
    // which audio this TV cannot decode, not merely that nothing played.
    std::vector<std::string> names;
    for (const player::AudioCandidate& candidate : audio) {
        if (candidate.codec.empty()) continue;
        std::string name = candidate.codec;
        for (char& c : name) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        if (std::find(names.begin(), names.end(), name) != names.end()) continue;
        names.push_back(std::move(name));
    }
    if (names.empty()) return std::string(error);
    std::string codecs;
    for (const std::string& name : names) {
        if (!codecs.empty()) codecs += "/";
        codecs += name;
    }
    return codecs + " audio is not supported by this TV and no other track exists";
}

Application::Application(std::unique_ptr<ShellRuntime> shell, PlayerBinding player)
    : shell_(std::move(shell)), player_(std::move(player)) {
    dvP7RawRouteAllowed_ = devFlagEnabled(kDolbyVisionP7RawFlag);
    shell_->setPlayerInput([this](ui::RemoteKey key, ui::FrameTime now) {
        return handleGuardedKey(key, now);
    });
    publishPresentedOverlay();
    refreshSnapshot();
}

std::string Application::currentOverlaySignature() const {
    std::string out;
    out += std::to_string(static_cast<int>(phase_));
    out += "|";
    if (recoverySheet_) {
        out += "recovery:";
        out += recoverySheet_->focusedId();
    } else if (resumePrompt_) {
        out += "resume:";
        out += resumePrompt_->focusedId();
    } else if (upNextActive_ && (phase_ == Phase::UpNextCountdown ||
                                 !hud_ || (!hud_->visible() && !hud_->hasTopLayer()))) {
        out += "upnext:";
        out += upNextFocusDismiss_ ? "dismiss" : "play";
    } else if (showSkipSegmentOverlay()) {
        out += "skip:";
        out += std::to_string(activeSkipSegment_->chapterIndex);
    } else if (hud_) {
        out += "hud:";
        out += hud_->visible() ? "1" : "0";
        out += ":";
        out += hud_->focusedId();
        if (const auto preview = hud_->scrubPreviewNs())
            out += ":scrub:" + std::to_string(*preview);
        if (const ui::TrackMenu* menu = hud_->trackMenu()) {
            out += ":track-";
            out += menu->model().kind == ui::TrackMenuModel::Kind::Audio ? "audio" : "subs";
            out += ":";
            out += menu->focusedId();
        } else if (const ui::ChapterMenu* chapter = hud_->chapterMenu()) {
            out += ":chapters:";
            out += std::to_string(chapter->focusedIndex());
        } else if (const ui::SubtitleOptions* options = hud_->subtitleOptions()) {
            out += ":subs-options:";
            out += options->focusedId();
        }
    } else {
        out += "none";
    }
    if (startRefused_) out += ":refused";
    return out;
}

void Application::publishPresentedOverlay() {
    const std::string signature = currentOverlaySignature();
    if (signature != presentedOverlay_.signature)
        ++presentedOverlay_.revision;
    presentedOverlay_.signature = signature;
}

KeyResult Application::handleGuardedKey(ui::RemoteKey key, ui::FrameTime now) {
    const bool activation = key == ui::RemoteKey::Enter || key == ui::RemoteKey::Back ||
                            key == ui::RemoteKey::LongPress;
    if (activation && currentOverlaySignature() != presentedOverlay_.signature) {
        // The layer changed since the last presented frame (for example an OK
        // just opened Subtitles): this queued OK/Back is discarded, never
        // applied to the newly revealed control.
        return KeyResult::refused("interaction changed");
    }
    const bool handled = handleKey(key, now);
    if (!handled) return KeyResult(false);
    return KeyResult::applied();
}

CommandAck Application::submit(const AppCommand& cmd) {
    CommandAck ack;
    ShellRuntime::CommandOp op = ShellRuntime::CommandOp::Key;
    switch (cmd.kind) {
        case AppCommand::Kind::Key: op = ShellRuntime::CommandOp::Key; break;
        case AppCommand::Kind::AddSource: op = ShellRuntime::CommandOp::AddSource; break;
        case AppCommand::Kind::RemoveSource: op = ShellRuntime::CommandOp::RemoveSource; break;
        case AppCommand::Kind::OpenSource: op = ShellRuntime::CommandOp::OpenSource; break;
    }
    ack.id = shell_->submit(op, cmd.key, cmd.uri, ack.error);
    ack.accepted = ack.id != 0;
    return ack;
}

bool Application::enqueue(ui::RemoteKey key) { return shell_->enqueue(key); }

CommandResult Application::completion(std::uint64_t id) const { return shell_->completion(id); }

void Application::setTextEngine(const ui::TextEngine* engine) {
    textEngine_ = engine;
    shell_->setTextEngine(engine);
}

void Application::setLibrary(std::shared_ptr<const media::LibraryStore> library) {
    if (library_ == library) return; // unchanged committed snapshot
    library_ = library;
    const std::vector<media::DirectPlayPin> pins =
        library ? library->pins() : std::vector<media::DirectPlayPin>{};
    shell_->setLibrary(std::move(library));
    shell_->setDirectPlayPins(pins);
    refreshSnapshot(); // the browser changed, not the playback attempt
}

void Application::setPreferenceSink(
    std::function<void(const media::TrackPreference&)> sink) {
    preferenceSink_ = std::move(sink);
}

void Application::setDirectPlayPinSink(
    std::function<void(const media::DirectPlayPin&)> sink) {
    if (shell_) shell_->setDirectPlayPinSink(std::move(sink));
}

bool Application::requestEtherGrantRenewal(const media::DirectPlayBinding& binding,
                                           std::uint64_t attempt,
                                           std::uint64_t oldGeneration) {
    return shell_ && shell_->requestEtherGrantRenewal(binding, attempt, oldGeneration);
}

void Application::setProfileScope(std::string profileScope) {
    profileScope_ = profileScope.empty() ? std::string(media::kLocalProfileScope)
                                         : std::move(profileScope);
}

void Application::resetPreferenceTracking() {
    audioChoiceOwed_ = false;
    audioChoiceReason_.clear();
    audioChoiceReasonText_.clear();
    audioPreferenceRestored_ = false;
    restoredAudioIndex_ = -1;
    restoredSubtitleTarget_.reset();
    subtitleRestorePending_ = false;
    audioPreferenceNoticeShown_ = false;
    subtitlePreferenceNoticeShown_ = false;
    pendingAudioPreference_ = PendingAudioPreference{};
    preferenceAudio_ = PreferenceEvidence{};
    preferenceSubtitle_ = PreferenceEvidence{};
    restoredSubtitleControls_.reset();
    subtitleControlsRestorePending_ = false;
}

void Application::evaluateTrackPreferences() {
    preferenceAudio_ = PreferenceEvidence{};
    preferenceSubtitle_ = PreferenceEvidence{};
    restoredSubtitleControls_.reset();
    subtitleControlsRestorePending_ = false;
    subtitleControls_ = player::SubtitleControls{};
    subtitleControlsSavePending_ = false;
    audioChoiceOwed_ = probe_.audioChoiceRequired;
    audioChoiceReason_.clear();
    audioChoiceReasonText_.clear();
    audioPreferenceRestored_ = false;
    restoredAudioIndex_ = -1;
    restoredSubtitleTarget_.reset();
    subtitleRestorePending_ = false;

    const std::string currentSeriesId =
        (shell_ && pendingDirectPlay_) ? shell_->etherSeriesIdForItem(pendingDirectPlay_->itemId)
                                       : std::string();
    const std::string seriesMediaId =
        currentSeriesId.empty() ? std::string() : ("ether-series:" + currentSeriesId);

    const auto lookup = [&](media::TrackKind kind, const char* kindName,
                            PreferenceEvidence& evidence,
                            bool& fromSeriesFallback) -> const media::TrackPreference* {
        fromSeriesFallback = false;
        evidence.kind = kindName;
        if (!pendingSourceId_.empty()) evidence.sourceId = pendingSourceId_;
        if (pendingSourceId_.empty()) {
            evidence.restored = false;
            evidence.reason = "source-unknown";
            return nullptr;
        }
        if (probe_.resourceIdentity.empty() ||
            probe_.identityStrength == media::IdentityStrength::Unknown) {
            evidence.restored = false;
            evidence.reason = "identity-unknown";
            return nullptr;
        }
        // Remembered tracks require the exact verified edition identity. An
        // uncertain identity may still be offered the resume question, but it
        // never auto-restores a saved track choice.
        if (probe_.identityStrength != media::IdentityStrength::Verified) {
            evidence.restored = false;
            evidence.reason = "identity-uncertain";
            return nullptr;
        }
        if (!library_) {
            evidence.restored = false;
            evidence.reason = "no-preference";
            return nullptr;
        }
        const media::TrackPreference* saved =
            library_->findPreference(probe_.resourceIdentity, pendingSourceId_, kind, profileScope_);
        if (!saved && !seriesMediaId.empty()) {
            saved = library_->findPreference(seriesMediaId, "ether-series", kind, profileScope_);
            if (saved) fromSeriesFallback = true;
        }
        if (!saved) {
            bool profileMismatch = false;
            bool editionMismatch = false;
            bool sourceMismatch = false;
            for (const media::TrackPreference& record : library_->preferences()) {
                if (record.kind != kind) continue;
                if (record.sourceId == pendingSourceId_ &&
                    record.mediaId == probe_.resourceIdentity &&
                    record.profileScope != profileScope_)
                    profileMismatch = true;
                else if (record.profileScope == profileScope_ &&
                         record.sourceId == pendingSourceId_ &&
                         record.mediaId != probe_.resourceIdentity)
                    editionMismatch = true;
                else if (record.profileScope == profileScope_ &&
                         record.mediaId == probe_.resourceIdentity &&
                         record.sourceId != pendingSourceId_)
                    sourceMismatch = true;
            }
            evidence.restored = false;
            evidence.reason = profileMismatch   ? "profile-mismatch"
                              : editionMismatch ? "edition-mismatch"
                              : sourceMismatch  ? "source-mismatch"
                                                : "no-preference";
            return nullptr;
        }
        if (!fromSeriesFallback && saved->identityStrength != probe_.identityStrength) {
            evidence.restored = false;
            evidence.reason = "edition-mismatch";
            return nullptr;
        }
        if (!saved->stableTrackId.empty()) evidence.stableTrackId = saved->stableTrackId;
        evidence.explicitOff = saved->explicitOff;
        return saved;
    };

    bool audioFromSeries = false;
    const media::TrackPreference* savedAudio =
        lookup(media::TrackKind::Audio, "audio", preferenceAudio_, audioFromSeries);
    if (savedAudio) {
        const PreferenceMatch match =
            audioFromSeries
                ? matchSeriesLanguagePreference(probe_, *savedAudio, player::StreamKind::Audio)
                : matchSavedPreference(probe_, *savedAudio, player::StreamKind::Audio);
        if (match.outcome == PreferenceMatch::Outcome::Unique && match.stream) {
            const player::AudioRouteResult route = player::buildNativeAudioRoute(*match.stream);
            if (!route.supported) {
                preferenceAudio_.restored = false;
                preferenceAudio_.reason = "preferred-unsupported";
                audioChoiceOwed_ = true;
                audioChoiceReason_ = "preferred-unsupported";
                audioChoiceReasonText_ =
                    "Saved audio track is not supported by this route; choose audio";
            } else {
                decisionAudioIndex_ = match.stream->index;
                audioPreferenceRestored_ = true;
                restoredAudioIndex_ = match.stream->index;
                preferenceAudio_.restored = true;
                preferenceAudio_.reason = match.reason;
                audioChoiceOwed_ = false;
            }
        } else {
            const bool ambiguous = match.outcome == PreferenceMatch::Outcome::Ambiguous;
            const std::string reason = match.outcome == PreferenceMatch::Outcome::Unique
                                           ? std::string("track-missing")
                                           : match.reason;
            preferenceAudio_.restored = false;
            preferenceAudio_.reason = reason;
            audioChoiceOwed_ = true;
            audioChoiceReason_ = reason;
            audioChoiceReasonText_ = ambiguous
                                         ? "Saved audio choice matches more than one track; choose audio"
                                         : "Saved audio track is missing from this edition; choose audio";
        }
    }

    bool subtitleFromSeries = false;
    const media::TrackPreference* savedSubtitle =
        lookup(media::TrackKind::Subtitle, "subtitle", preferenceSubtitle_, subtitleFromSeries);
    if (savedSubtitle) {
        const PreferenceMatch match =
            subtitleFromSeries
                ? matchSeriesLanguagePreference(probe_, *savedSubtitle, player::StreamKind::Subtitle)
                : matchSavedPreference(probe_, *savedSubtitle, player::StreamKind::Subtitle);
        if (match.outcome == PreferenceMatch::Outcome::Unique &&
            (savedSubtitle->explicitOff || match.stream)) {
            restoredSubtitleTarget_ = savedSubtitle->explicitOff ? -1 : match.stream->index;
            subtitleRestorePending_ = true;
            preferenceSubtitle_.restored = true;
            preferenceSubtitle_.reason = match.reason;
            preferenceSubtitle_.explicitOff = savedSubtitle->explicitOff;
            player::SubtitleControls restored;
            restored.delayMs = savedSubtitle->subtitleDelayMs;
            restored.sizeIndex = savedSubtitle->subtitleSizeIndex;
            restored.offset = static_cast<player::SubtitleOffset>(
                std::clamp(savedSubtitle->subtitleOffset, 0, 2));
            restored.background = static_cast<player::SubtitleBackground>(
                std::clamp(savedSubtitle->subtitleBackground, 0, 2));
            restored.normalize();
            restoredSubtitleControls_ = restored;
            subtitleControlsRestorePending_ = true;
        } else {
            preferenceSubtitle_.restored = false;
            preferenceSubtitle_.reason =
                match.outcome == PreferenceMatch::Outcome::Unique ? std::string("track-missing")
                                                                  : match.reason;
        }
    }
}

bool Application::observedPlaying() const {
    return player_.playingObserved && player_.playingObserved();
}

ui::PlayerHudModel Application::currentHudModel() const {
    ui::PlayerHudModel model = player_.hudModel ? player_.hudModel() : ui::PlayerHudModel{};
    if (player_.holdReason && player_.holdReason() != player::HoldReason::None)
        model.buffering = true;
    model.nextEpisodeLabel = nextEpisodeShortLabel();
    return model;
}

bool Application::isCreditsChapter(std::string_view chapterName) {
    if (chapterName.empty()) return false;
    std::string lower;
    lower.reserve(chapterName.size());
    for (char c : chapterName)
        lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    // Never mistake opening credits ("Opening Credits") for ending credits.
    if (lower.find("opening") != std::string::npos || lower.find("intro") != std::string::npos)
        return false;
    if (lower.find("credit") != std::string::npos ||
        lower.find("outro") != std::string::npos ||
        lower.find("ending") != std::string::npos ||
        lower.find("epilogue") != std::string::npos ||
        lower.find("end titles") != std::string::npos ||
        lower.find("closing") != std::string::npos ||
        lower.find("staff roll") != std::string::npos ||
        lower.find("preview") != std::string::npos ||
        lower.find("next episode") != std::string::npos ||
        lower.find("next on") != std::string::npos) {
        return true;
    }
    // Standalone anime ending markers ("ED", "ED1", "ED 2", "ED Theme") without
    // false-matching words like "redacted" or "wedding".
    const auto isAlnum = [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
    };
    for (std::size_t pos = 0; (pos = lower.find("ed", pos)) != std::string::npos; pos += 2) {
        const bool leftBound = (pos == 0) || !isAlnum(lower[pos - 1]);
        std::size_t after = pos + 2;
        if (after < lower.size() && lower[after] >= '0' && lower[after] <= '9') ++after;
        const bool rightBound = (after == lower.size()) || !isAlnum(lower[after]);
        if (leftBound && rightBound) return true;
    }
    return false;
}

std::optional<std::int64_t> Application::effectiveEndPositionNs(
    const player::ChapterNavigation* chapters, std::int64_t durationNs,
    const std::vector<ether::SkipMarker>* externalMarkers) {
    // Only boundaries in the second half (>= 55% of duration, or > 0 when
    // duration is unknown) can represent the ending/credits boundary.
    const std::int64_t minStartNs = durationNs > 0 ? (durationNs * 55 / 100) : 1;
    if (chapters && !chapters->empty()) {
        for (const player::ChapterEntry& entry : chapters->entries()) {
            if (entry.startNs < minStartNs) continue;
            std::string_view name = entry.label;
            if (const std::size_t sep = name.find(" - "); sep != std::string_view::npos) {
                name = name.substr(sep + 3);
            } else {
                continue; // unnamed timestamp-only chapter
            }
            if (isCreditsChapter(name)) return entry.startNs;
        }
    }
    if (externalMarkers && !externalMarkers->empty()) {
        std::optional<std::int64_t> earliest;
        for (const ether::SkipMarker& m : *externalMarkers) {
            if (m.kind != "credits") continue;
            if (m.startSeconds < 0.0 || m.endSeconds <= m.startSeconds) continue;
            const std::int64_t startNs = static_cast<std::int64_t>(std::llround(m.startSeconds * 1e9));
            if (startNs < minStartNs) continue;
            if (durationNs > 0 && startNs >= durationNs) continue;
            if (!earliest || startNs < *earliest) earliest = startNs;
        }
        if (earliest) return earliest;
    }
    return std::nullopt;
}

std::optional<Application::SkipSegment> Application::detectSkipSegment(
    const player::ChapterNavigation* chapters, std::int64_t positionNs,
    std::int64_t durationNs, const std::vector<ether::SkipMarker>* externalMarkers) {
    if (positionNs < 0) return std::nullopt;
    constexpr std::int64_t kMinSkipSpanNs = 10'000'000'000LL;   // 10 s
    constexpr std::int64_t kMaxSkipSpanNs = 240'000'000'000LL;  // 4 min
    constexpr std::int64_t kHideLeadNs = 2'000'000'000LL;       // hide 2 s before end

    if (chapters && !chapters->empty()) {
        const int idx = chapters->currentIndex(positionNs);
        const auto& entries = chapters->entries();
        if (idx >= 0 && idx + 1 < static_cast<int>(entries.size())) {
            const std::int64_t startNs = entries[idx].startNs;
            const std::int64_t endNs = entries[idx + 1].startNs;
            const std::int64_t spanNs = endNs - startNs;
            if (spanNs >= kMinSkipSpanNs && spanNs <= kMaxSkipSpanNs &&
                (durationNs <= 0 || startNs <= durationNs * 40 / 100) &&
                positionNs >= startNs && positionNs < endNs - kHideLeadNs) {
                std::string_view name = entries[idx].label;
                if (const std::size_t sep = name.find(" - "); sep != std::string_view::npos) {
                    name = name.substr(sep + 3);
                } else {
                    name = {};
                }
                if (!name.empty()) {
                    std::string lower;
                    lower.reserve(name.size());
                    for (char c : name)
                        lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));

                    // Exclude ending/outro/credits chapters unless explicitly "opening credits".
                    const bool excluded =
                        lower.find("ending") != std::string::npos ||
                        lower.find("outro") != std::string::npos ||
                        lower.find("epilogue") != std::string::npos ||
                        lower.find("preview") != std::string::npos;
                    if (!excluded) {
                        auto makeSeg = [&](SkipSegmentKind kind) {
                            return SkipSegment{kind, idx, idx + 1, startNs, endNs};
                        };
                        if (lower.find("recap") != std::string::npos ||
                            lower.find("previously on") != std::string::npos ||
                            lower.find("last time") != std::string::npos) {
                            return makeSeg(SkipSegmentKind::Recap);
                        }
                        if (lower.find("intro") != std::string::npos ||
                            lower.find("opening") != std::string::npos ||
                            lower.find("title sequence") != std::string::npos ||
                            lower.find("main title") != std::string::npos ||
                            lower.find("theme song") != std::string::npos) {
                            return makeSeg(SkipSegmentKind::Intro);
                        }
                        // Standalone anime opening markers ("OP", "OP1", "OP 2", "OP Theme") without
                        // false-matching words like "episode", "stop", "hope", or "shop".
                        const auto isAlnum = [](char c) {
                            return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
                        };
                        for (std::size_t pos = 0; (pos = lower.find("op", pos)) != std::string::npos;
                             pos += 2) {
                            const bool leftBound = (pos == 0) || !isAlnum(lower[pos - 1]);
                            std::size_t after = pos + 2;
                            if (after < lower.size() && lower[after] >= '0' && lower[after] <= '9')
                                ++after;
                            const bool rightBound = (after == lower.size()) || !isAlnum(lower[after]);
                            if (leftBound && rightBound) return makeSeg(SkipSegmentKind::Intro);
                        }
                    }
                }
            }
        }
    }

    // Fallback to Ether/TheIntroDB markers when container chapters didn't match.
    if (externalMarkers && !externalMarkers->empty()) {
        for (std::size_t i = 0; i < externalMarkers->size(); ++i) {
            const ether::SkipMarker& m = (*externalMarkers)[i];
            if (m.kind != "intro" && m.kind != "recap") continue;
            if (m.startSeconds < 0.0 || m.endSeconds <= m.startSeconds) continue;
            const std::int64_t startNs = static_cast<std::int64_t>(std::llround(m.startSeconds * 1e9));
            const std::int64_t endNs = static_cast<std::int64_t>(std::llround(m.endSeconds * 1e9));
            const std::int64_t spanNs = endNs - startNs;
            if (spanNs < kMinSkipSpanNs || spanNs > kMaxSkipSpanNs) continue;
            if (durationNs > 0 && startNs > durationNs * 40 / 100) continue;
            if (positionNs < startNs || positionNs >= endNs - kHideLeadNs) continue;
            const SkipSegmentKind kind =
                m.kind == "recap" ? SkipSegmentKind::Recap : SkipSegmentKind::Intro;
            return SkipSegment{kind, -(1000 + static_cast<int>(i)), -1, startNs, endNs};
        }
    }
    return std::nullopt;
}

bool Application::showSkipSegmentOverlay() const {
    return phase_ == Phase::Playing && activeSkipSegment_.has_value() && !recoverySheet_ &&
           !resumePrompt_ && !upNextActive_ &&
           (!hud_ || (!hud_->visible() && !hud_->hasTopLayer()));
}

void Application::rebuildSkipSegmentElement() {
    skipSegmentRoot_ = ui::Element{};
    if (!activeSkipSegment_) return;

    const int left = ui::theme::kCanvasWidth - kSkipSegmentWidth - kUpNextMarginX;
    const int top = ui::theme::kCanvasHeight - kSkipSegmentHeight - kUpNextMarginBottom;
    skipSegmentRoot_.id = std::string(kSkipSegmentRootId);
    skipSegmentRoot_.style.flow = ui::Flow::Column;
    skipSegmentRoot_.style.padding =
        ui::Insets{left, top, kUpNextMarginX, kUpNextMarginBottom};

    ui::Element btn;
    btn.type = ui::ElementType::Button;
    btn.id = std::string(kSkipSegmentBtnId);
    btn.text = activeSkipSegment_->kind == SkipSegmentKind::Recap ? "Skip Recap" : "Skip Intro";
    btn.focusable = true;
    btn.style.centered = true;
    btn.style.decoration = ui::Decoration::Action;
    btn.style.icon = ui::IconKind::NextChapter;
    btn.style.iconSize = 20;
    btn.style.width = ui::AxisSize{kSkipSegmentWidth};
    btn.style.height = ui::AxisSize{kSkipSegmentHeight};
    btn.style.radius = kSkipSegmentHeight / 2;
    btn.style.background = ui::Rgb{245, 247, 252};
    btn.style.opacity = 248;
    btn.style.borderColor = ui::Rgb{255, 255, 255};
    btn.style.borderAlpha = 180;
    btn.style.borderWidth = 1;
    btn.style.text = ui::theme::weightedStyle(ui::TextRole::Control, ui::FontWeight::SemiBold, 22);
    skipSegmentRoot_.children.push_back(std::move(btn));
    ui::solveLayout(skipSegmentRoot_,
                    ui::LayoutConstraints{ui::theme::kCanvasWidth, ui::theme::kCanvasHeight});
}

void Application::updateSkipSegment(std::int64_t positionNs, std::int64_t durationNs) {
    const auto externalMarkers =
        shell_ ? shell_->markersForPlayback() : std::vector<ether::SkipMarker>{};
    auto detected = detectSkipSegment(chapters_.get(), positionNs, durationNs, &externalMarkers);
    if (detected && std::find(dismissedSkipChapters_.begin(), dismissedSkipChapters_.end(),
                              detected->chapterIndex) != dismissedSkipChapters_.end()) {
        detected.reset();
    }
    if (detected == activeSkipSegment_) return;
    activeSkipSegment_ = detected;
    rebuildSkipSegmentElement();
}

bool Application::handleSkipSegmentKey(ui::RemoteKey key, ui::FrameTime now) {
    if (!showSkipSegmentOverlay()) return false;
    if (key == ui::RemoteKey::Enter) {
        const SkipSegment seg = *activeSkipSegment_;
        dismissedSkipChapters_.push_back(seg.chapterIndex);
        activeSkipSegment_.reset();
        skipSegmentRoot_ = ui::Element{};
        std::string error;
        requestedChapter_ = seg.targetChapterIndex;
        const bool ok = (seg.targetChapterIndex >= 0 && player_.seekChapter)
                            ? player_.seekChapter(seg.targetChapterIndex, error)
                            : (player_.seekTo && player_.seekTo(seg.endNs, error));
        if (!ok) {
            shell_->setSourceStatus("Seek refused");
            publishNotice(PlaybackNoticeKind::Refusal,
                          classifyCommon(PlaybackNoticeReason::SeekRefused, error), "seek",
                          error.empty() ? std::string("Seek refused")
                                        : "Seek refused: " + error,
                          now);
        } else {
            presentedOverlay_.signature.clear();
            shell_->setSourceStatus(seg.kind == SkipSegmentKind::Recap ? "Skipped recap"
                                                                       : "Skipped intro");
        }
        return true;
    }
    if (key == ui::RemoteKey::Back) {
        dismissedSkipChapters_.push_back(activeSkipSegment_->chapterIndex);
        activeSkipSegment_.reset();
        skipSegmentRoot_ = ui::Element{};
        presentedOverlay_.signature.clear();
        return true;
    }
    return false;
}

std::string Application::nextEpisodeShortLabel() const {
    if (!shell_) return {};
    const auto next = shell_->nextEpisodeForPlayback();
    if (!next || next->contentId.empty()) return {};
    if (next->seasonNumber > 0 && next->episodeNumber > 0)
        return "S" + std::to_string(next->seasonNumber) + " E" +
               std::to_string(next->episodeNumber);
    return next->title.empty() ? std::string("Next") : next->title;
}

void Application::resetUpNextState() {
    upNextActive_ = false;
    upNextDismissed_ = false;
    upNextPrewarmed_ = false;
    upNextFocusDismiss_ = false;
    upNextRemainingMs_ = kUpNextCountdownMs;
    upNextShownSeconds_ = 10;
    upNextRoot_ = ui::Element{};
    activeSkipSegment_.reset();
    dismissedSkipChapters_.clear();
    skipSegmentRoot_ = ui::Element{};
    lastObservedPositionNs_ = 0;
    lastObservedDurationNs_ = 0;
}

void Application::activateUpNext(ui::FrameTime now) {
    if (upNextActive_ || upNextDismissed_) return;
    if (!shell_ || !shell_->nextEpisodeForPlayback()) return;
    upNextActive_ = true;
    upNextFocusDismiss_ = false;
    upNextRemainingMs_ = kUpNextCountdownMs;
    upNextShownSeconds_ = 10;
    upNextLastTick_ = now;
    rebuildUpNextElement();
}

void Application::rebuildUpNextElement() {
    upNextRoot_ = ui::Element{};
    if (!upNextActive_ || !shell_) return;
    const auto next = shell_->nextEpisodeForPlayback();
    if (!next || next->contentId.empty()) return;

    const int left = ui::theme::kCanvasWidth - kUpNextWidth - kUpNextMarginX;
    const int top = ui::theme::kCanvasHeight - kUpNextHeight - kUpNextMarginBottom;
    upNextRoot_.id = std::string(kUpNextRootId);
    upNextRoot_.style.flow = ui::Flow::Column;
    upNextRoot_.style.padding = ui::Insets{left, top, kUpNextMarginX, kUpNextMarginBottom};

    ui::Element card;
    card.id = std::string(kUpNextCardId);
    card.style.flow = ui::Flow::Column;
    card.style.gap = 12;
    card.style.padding = ui::Insets{24, 20, 24, 20};
    card.style.width = ui::AxisSize{kUpNextWidth};
    card.style.height = ui::AxisSize{kUpNextHeight};
    card.style.decoration = ui::Decoration::Glass;
    card.style.background = ui::Rgb{12, 16, 24};
    card.style.opacity = 236;
    card.style.radius = 22;
    card.style.borderColor = ui::Rgb{255, 255, 255};
    card.style.borderAlpha = 44;
    card.style.borderWidth = 1;

    std::string kicker = "UP NEXT";
    if (next->seasonNumber > 0 && next->episodeNumber > 0) {
        kicker += "  \xC2\xB7  S" + std::to_string(next->seasonNumber) + " E" +
                  std::to_string(next->episodeNumber);
    }
    ui::Element kickerEl;
    kickerEl.type = ui::ElementType::Label;
    kickerEl.id = "up-next-kicker";
    kickerEl.text = std::move(kicker);
    kickerEl.style.height = ui::AxisSize{24};
    kickerEl.style.text = ui::theme::weightedStyle(ui::TextRole::Caption, ui::FontWeight::Bold, 18);
    kickerEl.style.text.color = ui::Rgb{132, 184, 255};
    card.children.push_back(std::move(kickerEl));

    ui::Element titleEl;
    titleEl.type = ui::ElementType::Label;
    titleEl.id = "up-next-title";
    titleEl.text = next->title.empty() ? nextEpisodeShortLabel() : next->title;
    titleEl.style.height = ui::AxisSize{34};
    titleEl.style.text = ui::theme::weightedStyle(ui::TextRole::Heading, ui::FontWeight::Bold, 26);
    titleEl.style.text.color = ui::Rgb{250, 251, 255};
    card.children.push_back(std::move(titleEl));

    // Thin countdown progress bar draining from 10 s to 0 s.
    const int barW = kUpNextWidth - 48;
    const double frac = std::clamp(
        double(upNextRemainingMs_) / double(kUpNextCountdownMs), 0.0, 1.0);
    ui::Element barBg;
    barBg.id = "up-next-bar-bg";
    barBg.style.width = ui::AxisSize{barW};
    barBg.style.height = ui::AxisSize{5};
    barBg.style.radius = 3;
    barBg.style.background = ui::Rgb{255, 255, 255};
    barBg.style.opacity = 52;
    ui::Element barFill;
    barFill.id = "up-next-bar-fill";
    barFill.style.width = ui::AxisSize{std::max(0, int(barW * frac))};
    barFill.style.height = ui::AxisSize{5};
    barFill.style.radius = 3;
    barFill.style.background = ui::Rgb{132, 184, 255};
    barBg.children.push_back(std::move(barFill));
    card.children.push_back(std::move(barBg));

    ui::Element actions;
    actions.id = "up-next-actions";
    actions.style.flow = ui::Flow::Row;
    actions.style.gap = 14;
    actions.style.height = ui::AxisSize{50};

    const int secs = std::max(0, upNextShownSeconds_);
    ui::Element playBtn;
    playBtn.type = ui::ElementType::Button;
    playBtn.id = std::string(kUpNextPlayId);
    playBtn.text = "Play Next (" + std::to_string(secs) + "s)";
    playBtn.focusable = true;
    playBtn.style.centered = true;
    playBtn.style.decoration = ui::Decoration::Action;
    playBtn.style.width = ui::AxisSize{268};
    playBtn.style.height = ui::AxisSize{50};
    playBtn.style.radius = 25;
    playBtn.style.background = ui::Rgb{44, 78, 146};
    playBtn.style.opacity = 240;
    playBtn.style.borderColor = ui::Rgb{164, 206, 255};
    playBtn.style.borderAlpha = 110;
    playBtn.style.borderWidth = 1;
    playBtn.style.text = ui::theme::weightedStyle(ui::TextRole::Control, ui::FontWeight::SemiBold, 20);
    actions.children.push_back(std::move(playBtn));

    ui::Element dismissBtn;
    dismissBtn.type = ui::ElementType::Button;
    dismissBtn.id = std::string(kUpNextDismissId);
    dismissBtn.text = "Dismiss";
    dismissBtn.focusable = true;
    dismissBtn.style.centered = true;
    dismissBtn.style.decoration = ui::Decoration::Action;
    dismissBtn.style.width = ui::AxisSize{170};
    dismissBtn.style.height = ui::AxisSize{50};
    dismissBtn.style.radius = 25;
    dismissBtn.style.background = ui::Rgb{32, 36, 48};
    dismissBtn.style.opacity = 220;
    dismissBtn.style.borderColor = ui::Rgb{255, 255, 255};
    dismissBtn.style.borderAlpha = 36;
    dismissBtn.style.borderWidth = 1;
    dismissBtn.style.text = ui::theme::weightedStyle(ui::TextRole::Control, ui::FontWeight::SemiBold, 20);
    actions.children.push_back(std::move(dismissBtn));

    card.children.push_back(std::move(actions));
    upNextRoot_.children.push_back(std::move(card));
    ui::solveLayout(upNextRoot_,
                    ui::LayoutConstraints{ui::theme::kCanvasWidth, ui::theme::kCanvasHeight});
}

void Application::advanceToNextEpisode(ui::FrameTime now) {
    if (!shell_) {
        finishAttempt();
        return;
    }
    if (player_.active && player_.active()) {
        std::string error;
        if (player_.stop) player_.stop("Next episode", error);
    }
    finishAttempt();
    if (!shell_->startNextEpisode(now)) shell_->setSourceStatus("No next episode available");
}

void Application::updateUpNextOverlay(ui::FrameTime now, bool paused) {
    if (!upNextActive_) return;
    if (!shell_ || !shell_->nextEpisodeForPlayback()) {
        upNextActive_ = false;
        upNextRoot_ = ui::Element{};
        return;
    }
    const std::int64_t dtMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                  now - upNextLastTick_)
                                  .count();
    upNextLastTick_ = now;
    if (!paused && dtMs > 0) {
        upNextRemainingMs_ = std::max<std::int64_t>(0, upNextRemainingMs_ - std::min<std::int64_t>(dtMs, 500));
    }
    const int shownSecs = static_cast<int>((upNextRemainingMs_ + 999) / 1000);
    if (shownSecs != upNextShownSeconds_ || upNextRoot_.children.empty()) {
        upNextShownSeconds_ = shownSecs;
        rebuildUpNextElement();
    } else if (ui::Element* fill = ui::findElement(upNextRoot_, "up-next-bar-fill")) {
        const int barW = kUpNextWidth - 48;
        const double frac = std::clamp(
            double(upNextRemainingMs_) / double(kUpNextCountdownMs), 0.0, 1.0);
        fill->style.width = ui::AxisSize{std::max(0, int(barW * frac))};
        ui::solveLayout(upNextRoot_,
                        ui::LayoutConstraints{ui::theme::kCanvasWidth, ui::theme::kCanvasHeight});
    }
    if (upNextRemainingMs_ <= 0) {
        advanceToNextEpisode(now);
    }
}

bool Application::handleUpNextKey(ui::RemoteKey key, ui::FrameTime now) {
    if (!upNextActive_) return false;
    switch (key) {
        case ui::RemoteKey::Left:
            upNextFocusDismiss_ = false;
            return true;
        case ui::RemoteKey::Right:
            upNextFocusDismiss_ = true;
            return true;
        case ui::RemoteKey::Enter:
            if (upNextFocusDismiss_) {
                upNextDismissed_ = true;
                upNextActive_ = false;
                upNextRoot_ = ui::Element{};
                if (phase_ == Phase::UpNextCountdown) finishAttempt();
            } else {
                advanceToNextEpisode(now);
            }
            return true;
        case ui::RemoteKey::Back:
        case ui::RemoteKey::LongPress:
            upNextDismissed_ = true;
            upNextActive_ = false;
            upNextRoot_ = ui::Element{};
            if (phase_ == Phase::UpNextCountdown) finishAttempt();
            return true;
        case ui::RemoteKey::Up:
        case ui::RemoteKey::Down:
            if (phase_ == Phase::Playing && hud_) {
                applyKeyToPlayer(key, now);
                return true;
            }
            return true;
    }
    return true;
}

player::TerminalReason Application::currentTerminalReason() const {
    if (player_.terminalReason) {
        const player::TerminalReason reason = player_.terminalReason();
        if (reason != player::TerminalReason::None) return reason;
    }
    if (player_.active && player_.active()) return player::TerminalReason::None;
    if (!player_.evidence || !stateProjectionEnabled_) return player::TerminalReason::None;
    const std::string text = player_.evidence();
    if (text.empty()) return player::TerminalReason::None;
    nlohmann::json parsed = nlohmann::json::parse(text, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object() || !parsed.contains("session") ||
        !parsed["session"].is_object())
        return player::TerminalReason::None;
    const auto& session = parsed["session"];
    if (!session.contains("terminalReason") || !session["terminalReason"].is_string())
        return player::TerminalReason::None;
    if (session["terminalReason"].get<std::string>() ==
        player::terminalReasonName(player::TerminalReason::RefillTimeout))
        return player::TerminalReason::RefillTimeout;
    return player::TerminalReason::None;
}

void Application::clearRecovery() {
    recoverySheet_.reset();
    recoveryReason_ = player::TerminalReason::None;
    recoveryUri_.clear();
    recoverySourceId_.clear();
    recoveryIdentity_.clear();
    recoveryDirectPlayItemId_.clear();
    recoveryPositionNs_.reset();
}

bool Application::directPlayFailure(std::string& reasonCode, std::string& detail) const {
    reasonCode.clear();
    detail.clear();
    if (!player_.evidence) return false;
    const std::string text = player_.evidence();
    if (text.empty()) return false;
    const nlohmann::json parsed = nlohmann::json::parse(text, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object()) return false;
    const auto dp = parsed.find("directPlay");
    if (dp == parsed.end() || !dp->is_object()) return false;
    if (!dp->contains("stage") || !(*dp)["stage"].is_string() ||
        (*dp)["stage"].get<std::string>() != "failed")
        return false;
    if (dp->contains("reasonCode") && (*dp)["reasonCode"].is_string())
        reasonCode = (*dp)["reasonCode"].get<std::string>();
    if (dp->contains("failureReason") && (*dp)["failureReason"].is_string())
        detail = (*dp)["failureReason"].get<std::string>();
    if (reasonCode.empty()) reasonCode = "DIRECT_PLAY_UNAVAILABLE";
    return true;
}

void Application::enterDirectPlayRecovery(const std::string& reasonCode,
                                          const std::string& detail, ui::FrameTime now) {
    if (phase_ == Phase::Recovering || recoverySheet_) return;
    const std::string code = reasonCode.empty() ? std::string("DIRECT_PLAY_UNAVAILABLE")
                                                : reasonCode;
    recoveryReason_ = player::TerminalReason::None;
    recoveryUri_ = pendingUri_;
    recoverySourceId_ = pendingSourceId_;
    recoveryIdentity_ = probe_.resourceIdentity;
    recoveryDirectPlayItemId_ = pendingDirectPlay_ ? pendingDirectPlay_->itemId : std::string();
    recoveryPositionNs_ = pendingIntent_ == media::PlayIntent::ResumeExact
                              ? pendingCheckpointNs_ : std::nullopt;
    if (!recoveryPositionNs_ && player_.verifiedPosition)
        recoveryPositionNs_ = player_.verifiedPosition();
    if (!recoveryPositionNs_) {
        const ui::PlayerHudModel model = currentHudModel();
        if (model.positionNs) recoveryPositionNs_ = model.positionNs;
    }
    if (!recoveryPositionNs_ && positionNs_) recoveryPositionNs_ = positionNs_;
    RetryRequest request;
    request.uri = recoveryUri_;
    request.sourceId = recoverySourceId_;
    if (pendingDirectPlay_) {
        request.directPlay = *pendingDirectPlay_;
        request.identity = pendingDirectPlay_->identityKey();
        request.identityStrength = media::IdentityStrength::Verified;
    } else {
        request.identity = recoveryIdentity_;
        request.identityStrength = probe_.identityStrength;
    }
    request.positionNs = recoveryPositionNs_.value_or(0);
    if (player_.audioSelection && !probe_.streams.empty())
        request.audioIndex = player_.audioSelection().activeIndex;
    retryRequest_ = std::move(request);
    if (player_.active && player_.active()) {
        std::string error;
        if (player_.stop) player_.stop("Stopped", error);
    }
    hud_.reset();
    resumePrompt_.reset();
    chapters_.reset();
    requestedChapter_ = -1;
    const std::string text = detail.empty() ? code : detail;
    recoverySheet_ = std::make_unique<ui::RecoverySheet>("Direct play unavailable", text, code,
                                                         now);
    phase_ = Phase::Recovering;
    shell_->setSourceStatus("Direct play unavailable: " + code);
    publishNotice(PlaybackNoticeKind::Persistent, PlaybackNoticeReason::DirectPlayUnavailable,
                  "playback.directPlay", "Direct play unavailable: " + code, now,
                  {"Retry", "Versions", "Back"});
}

void Application::enterRecovery(player::TerminalReason reason, ui::FrameTime now) {
    if (phase_ == Phase::Recovering || recoverySheet_) return;
    recoveryReason_ = reason;
    recoveryUri_ = pendingUri_;
    recoverySourceId_ = pendingSourceId_;
    recoveryIdentity_ = probe_.resourceIdentity;
    recoveryDirectPlayItemId_ = pendingDirectPlay_ ? pendingDirectPlay_->itemId : std::string();
    recoveryPositionNs_.reset();
    if (player_.verifiedPosition) recoveryPositionNs_ = player_.verifiedPosition();
    if (!recoveryPositionNs_) {
        const ui::PlayerHudModel model = currentHudModel();
        if (model.positionNs) recoveryPositionNs_ = model.positionNs;
    }
    if (!recoveryPositionNs_ && positionNs_) recoveryPositionNs_ = positionNs_;
    RetryRequest request;
    request.uri = recoveryUri_;
    request.sourceId = recoverySourceId_;
    if (pendingDirectPlay_) {
        request.directPlay = *pendingDirectPlay_;
        request.identity = pendingDirectPlay_->identityKey();
        request.identityStrength = media::IdentityStrength::Verified;
    } else {
        request.identity = recoveryIdentity_;
        request.identityStrength = probe_.identityStrength;
    }
    request.positionNs = recoveryPositionNs_.value_or(0);
    if (player_.audioSelection && !probe_.streams.empty())
        request.audioIndex = player_.audioSelection().activeIndex;
    retryRequest_ = std::move(request);
    if (player_.active && player_.active()) {
        std::string error;
        if (player_.stop) player_.stop("Stopped", error);
    }
    hud_.reset();
    resumePrompt_.reset();
    chapters_.reset();
    requestedChapter_ = -1;
    const std::string title = "Playback stopped";
    recoverySheet_ = std::make_unique<ui::RecoverySheet>(
        title, kRefillTimeoutText, kRefillTimeoutReasonCode, now);
    phase_ = Phase::Recovering;
    shell_->setSourceStatus(kRefillTimeoutText);
    publishNotice(PlaybackNoticeKind::Persistent, PlaybackNoticeReason::RefillTimeout,
                  "playback.refill", kRefillTimeoutText, now, {"Retry", "Versions", "Back"});
}

void Application::enterRetryMismatchRecovery(const std::string& detail, ui::FrameTime now) {
    if (player_.active && player_.active()) {
        std::string error;
        if (player_.stop) player_.stop("Stopped", error);
    }
    recoveryUri_ = pendingUri_;
    recoverySourceId_ = pendingSourceId_;
    recoveryIdentity_ = probe_.resourceIdentity;
    recoveryDirectPlayItemId_ = pendingDirectPlay_ ? pendingDirectPlay_->itemId : std::string();
    recoveryPositionNs_ = pendingCheckpointNs_;
    hud_.reset();
    resumePrompt_.reset();
    chapters_.reset();
    requestedChapter_ = -1;
    recoveryReason_ = player::TerminalReason::None;
    const bool versionsAvailable =
        (shell_ && shell_->hasVersionsForSource(pendingSourceId_, pendingUri_)) ||
        (shell_ && shell_->route() == "detail");
    ui::RecoverySheet::Actions actions;
    actions.retry = false;
    actions.versions = versionsAvailable;
    actions.back = true;
    const std::string text = detail.empty() ? std::string("This version changed") : detail;
    recoverySheet_ = std::make_unique<ui::RecoverySheet>(
        "Playback stopped", text, "EDITION_CHANGED", now, actions);
    phase_ = Phase::Recovering;
    shell_->setSourceStatus("This version is no longer available: " + text);
    publishNotice(PlaybackNoticeKind::Persistent, PlaybackNoticeReason::OperationRefused,
                  "playback.retry", "This version changed: " + text, now,
                  versionsAvailable ? std::vector<std::string>{"Versions", "Back"}
                                    : std::vector<std::string>{"Back"});
}

void Application::applyRecoveryChoice(ui::RecoverySheet::Choice choice, ui::FrameTime now) {
    if (!recoverySheet_) return;
    if (choice == ui::RecoverySheet::Choice::None) return;
    if (choice == ui::RecoverySheet::Choice::Retry) {
        RetryRequest request;
        if (retryRequest_) request = *retryRequest_;
        else {
            request.uri = recoveryUri_;
            request.sourceId = recoverySourceId_;
            request.identity = recoveryIdentity_;
            request.identityStrength = probe_.identityStrength;
            if (pendingDirectPlay_) {
                request.directPlay = *pendingDirectPlay_;
                request.identity = pendingDirectPlay_->identityKey();
                request.identityStrength = media::IdentityStrength::Verified;
            }
            request.positionNs = recoveryPositionNs_.value_or(0);
        }
        if (player_.active && player_.active()) {
            std::string error;
            if (player_.stop) player_.stop("Stopped", error);
        }
        const bool directPlayRetry =
            request.directPlay.has_value() && request.directPlay->pinned();
        if (directPlayRetry) {
            clearRecovery();
            dismissNotice();
            resetNoticeTracking();
            resetPreferenceTracking();
            pendingUri_.clear();
            pendingSourceId_.clear();
            pendingDirectPlay_.reset();
            pendingIntent_ = media::PlayIntent::RetryExact;
            pendingCheckpointNs_ = request.positionNs;
            phase_ = Phase::Idle;
            retryRequest_ = std::move(request);
            shell_->setPlayerSurfaceOwned(false);
            shell_->playerInputChanged();
            if (shell_->retryEtherDirectPlayBinding(*retryRequest_->directPlay,
                                                    retryRequest_->positionNs))
                return;
            retryRequest_.reset();
            pendingIntent_ = media::PlayIntent::PlayDefault;
            pendingCheckpointNs_.reset();
            shell_->setSourceStatus("Direct play unavailable: retry could not be requested");
            return;
        }
        // A local Retry without a proven identity can never verify the same
        // bytes: stay in recovery with Versions/Back rather than opening B.
        if (request.identity.empty() ||
            request.identityStrength == media::IdentityStrength::Unknown) {
            retryRequest_.reset();
            enterRetryMismatchRecovery("This version could not be verified", now);
            return;
        }
        clearRecovery();
        dismissNotice();
        resetNoticeTracking();
        resetPreferenceTracking();
        pendingUri_ = request.uri;
        pendingSourceId_ = request.sourceId;
        pendingDirectPlay_.reset();
        pendingIntent_ = media::PlayIntent::RetryExact;
        pendingCheckpointNs_ = request.positionNs;
        pendingPlayGeneration_ = shell_->playIntentGeneration();
        retryRequest_ = std::move(request);
        if (lastWindow_.ready && !lastWindow_.windowId.empty()) {
            beginAttempt(lastWindow_, now);
        } else {
            pendingAt_ = now;
            phase_ = Phase::AwaitingWindow;
            shell_->playerInputChanged();
        }
        return;
    }
    const std::string uri = recoveryUri_;
    const std::string sourceId = recoverySourceId_;
    const std::string directPlayItemId = recoveryDirectPlayItemId_;
    const bool wasDirectPlay = pendingDirectPlay_.has_value() || !directPlayItemId.empty();
    if (player_.active && player_.active()) {
        std::string error;
        if (player_.stop) player_.stop("Stopped", error);
    }
    clearRecovery();
    retryRequest_.reset();
    finishAttempt();
    if (choice == ui::RecoverySheet::Choice::Versions) {
        if (wasDirectPlay) {
            // Direct-play launched from Home Continue Watching has Home
            // underneath, not Detail: open Detail so the viewer actually lands
            // on the version picker!
            if (shell_->route() != "detail" && !directPlayItemId.empty())
                shell_->openDetailForItem(directPlayItemId, now);
        } else {
            shell_->openVersionsForSource(sourceId, uri, now);
        }
    }
}

void Application::saveTrackPreference(media::TrackPreference preference) {
    if (!preferenceSink_) return;
    if (preference.identityStrength != media::IdentityStrength::Verified) return;
    if (preference.profileScope.empty()) preference.profileScope = profileScope_;
    preferenceSink_(preference);
    // Also persist a language-based series fallback locally and sync to Ether
    // (PUT /api/v2/{audio,subtitle}-prefs/{series_id}) when playing a series episode.
    if (shell_ && pendingDirectPlay_ && (preference.explicitOff || !preference.language.empty())) {
        const std::string seriesId = shell_->etherSeriesIdForItem(pendingDirectPlay_->itemId);
        if (!seriesId.empty()) {
            media::TrackPreference seriesPref;
            seriesPref.profileScope = preference.profileScope;
            seriesPref.mediaId = "ether-series:" + seriesId;
            seriesPref.sourceId = "ether-series";
            seriesPref.identityStrength = media::IdentityStrength::Verified;
            seriesPref.kind = preference.kind;
            seriesPref.language = preference.language;
            seriesPref.explicitOff = preference.explicitOff;
            seriesPref.selectionRevision = preference.selectionRevision;
            seriesPref.subtitleDelayMs = preference.subtitleDelayMs;
            seriesPref.subtitleSizeIndex = preference.subtitleSizeIndex;
            seriesPref.subtitleOffset = preference.subtitleOffset;
            seriesPref.subtitleBackground = preference.subtitleBackground;
            preferenceSink_(seriesPref);
            if (preference.kind == media::TrackKind::Audio) {
                shell_->reportEtherAudioPref(seriesId, preference.language);
            } else {
                shell_->reportEtherSubtitlePref(seriesId, preference.language,
                                                preference.explicitOff);
            }
        }
    }
}

void Application::syncPendingAudioPreference(ui::FrameTime now) {
    if (!pendingAudioPreference_.valid || !observedPlaying()) return;
    PendingAudioPreference pending = std::move(pendingAudioPreference_);
    pendingAudioPreference_ = PendingAudioPreference{};
    if (pending.restored) {
        if (audioPreferenceRestored_ && pending.streamIndex == restoredAudioIndex_) {
            preferenceAudio_.applied = true;
            notePreferenceRestored(true, now);
        }
        return;
    }
    preferenceAudio_.kind = "audio";
    preferenceAudio_.sourceId = pending.preference.sourceId;
    preferenceAudio_.restored = false;
    preferenceAudio_.reason = "selection-applied";
    preferenceAudio_.explicitOff = false;
    preferenceAudio_.applied = true;
    preferenceAudio_.stableTrackId =
        pending.preference.stableTrackId.empty()
            ? std::optional<std::string>{}
            : std::optional<std::string>{pending.preference.stableTrackId};
    // Observed playback is the proof that lets this selection be remembered.
    saveTrackPreference(std::move(pending.preference));
}

void Application::notePreferenceRestored(bool audio, ui::FrameTime now) {
    if (audio) {
        if (audioPreferenceNoticeShown_) return;
        audioPreferenceNoticeShown_ = true;
        publishNotice(PlaybackNoticeKind::Success, PlaybackNoticeReason::PreferenceRestored,
                      std::string(kPreferenceOperation), "Restored saved audio choice", now);
        return;
    }
    if (subtitlePreferenceNoticeShown_) return;
    subtitlePreferenceNoticeShown_ = true;
    const bool off = preferenceSubtitle_.explicitOff.value_or(false);
    publishNotice(PlaybackNoticeKind::Success, PlaybackNoticeReason::PreferenceRestored,
                  std::string(kPreferenceOperation),
                  off ? "Restored saved subtitles off" : "Restored saved subtitle choice", now);
}

void Application::applyRestoredSubtitle(ui::FrameTime now) {
    if (!restoredSubtitleTarget_ || !subtitleRestorePending_) return;
    std::string error;
    bool ok = false;
    if (*restoredSubtitleTarget_ < 0) {
        ok = !player_.disableSubtitles || player_.disableSubtitles(error);
    } else {
        ok = player_.selectSubtitle && player_.selectSubtitle(*restoredSubtitleTarget_, error);
    }
    if (!ok) {
        subtitleRestorePending_ = false;
        preferenceSubtitle_.restored = false;
        preferenceSubtitle_.reason = "restore-refused";
        publishNotice(PlaybackNoticeKind::Refusal,
                      classifyCommon(PlaybackNoticeReason::SubtitleRefused, error),
                      "subtitle.restore", choiceRefused("Subtitles", error), now);
    }
}

void Application::applyRestoredSubtitleControls() {
    if (!subtitleControlsRestorePending_) return;
    subtitleControlsRestorePending_ = false;
    if (!restoredSubtitleControls_) return;
    if (restoredSubtitleTarget_ && *restoredSubtitleTarget_ < 0) return;
    player::SubtitleControls next = *restoredSubtitleControls_;
    next.normalize();
    std::string error;
    bool ok = true;
    if (player_.applySubtitleControls) ok = player_.applySubtitleControls(next, error);
    if (ok) subtitleControls_ = next;
}

void Application::attachSubtitleControls(media::TrackPreference& preference) const {
    preference.subtitleDelayMs = subtitleControls_.delayMs;
    preference.subtitleSizeIndex = subtitleControls_.sizeIndex;
    preference.subtitleOffset = static_cast<int>(subtitleControls_.offset);
    preference.subtitleBackground = static_cast<int>(subtitleControls_.background);
}

void Application::syncSubtitleOptionsModel() {
    if (!hud_) return;
    ui::SubtitleOptionsModel model;
    model.controls = subtitleControls_;
    const player::SelectionResult selection =
        player_.subtitleSelection ? player_.subtitleSelection() : player::SelectionResult{};
    const bool trackActive = selection.appliedKnown && selection.applied >= 0;
    if (player_.subtitleStyleSupported) {
        model.styleSupported = player_.subtitleStyleSupported();
        model.styleReason = player_.subtitleStyleReason ? player_.subtitleStyleReason() : "";
        if (!model.styleSupported && model.styleReason.empty())
            model.styleReason = "Active renderer cannot change subtitle style";
    } else if (trackActive) {
        // A simple binding without a capability callback: a selected text track
        // is treated as able to honour the built-in style (test doubles).
        model.styleSupported = true;
        model.styleReason.clear();
    } else {
        model.styleSupported = false;
        model.styleReason = "No subtitle track selected";
    }
    hud_->setSubtitleOptionsModel(model);
}

bool Application::saveSubtitleControlsPreference(ui::FrameTime now) {
    (void)now;
    if (!observedPlaying() || !player_.subtitleSelection) return false;
    const player::SelectionResult selection = player_.subtitleSelection();
    if (!selection.appliedKnown || selection.applied < 0) return false;
    if (pendingSourceId_.empty() || probe_.resourceIdentity.empty() ||
        probe_.identityStrength != media::IdentityStrength::Verified)
        return false;
    CandidateTrack candidate;
    if (!candidateForStreamIndex(probe_, player::StreamKind::Subtitle, selection.applied,
                                 candidate))
        return false;
    media::TrackPreference preference = makeStreamPreference(
        probe_, profileScope_, pendingSourceId_, probe_.resourceIdentity, probe_.identityStrength,
        media::TrackKind::Subtitle, candidate, selection.revision);
    attachSubtitleControls(preference);
    saveTrackPreference(std::move(preference));
    subtitleControlsSavePending_ = false;
    return true;
}

void Application::publishNotice(PlaybackNoticeKind kind, PlaybackNoticeReason reason,
                                std::string operationId, std::string text, ui::FrameTime now,
                                std::vector<std::string> recoveryActions) {
    const std::string reasonCode = playbackNoticeReasonCode(reason);
    const std::int64_t nowMs = frameTimeMs(now);
    if (notice_) {
        const PlaybackNotice& current = *notice_;
        // A persistent failure outranks a transient success from any operation.
        if (current.kind == PlaybackNoticeKind::Persistent &&
            kind == PlaybackNoticeKind::Success)
            return;
        // A lower-priority notice from another operation never covers a higher one.
        if (current.operationId != operationId && noticeRank(kind) < noticeRank(current.kind))
            return;
        // The same notice again is not a new publication: no extra event and the
        // original expiry stands.
        if (current.attempt == attempt_ && current.operationId == operationId &&
            current.kind == kind && current.reasonCode == reasonCode && current.text == text)
            return;
    }
    PlaybackNotice notice;
    notice.attempt = attempt_;
    notice.operationId = std::move(operationId);
    notice.kind = kind;
    notice.reasonCode = reasonCode;
    notice.text = std::move(text);
    notice.recoveryActions = std::move(recoveryActions);
    switch (kind) {
        case PlaybackNoticeKind::Info: notice.expiresAtMs = nowMs + kNoticeInfoMs; break;
        case PlaybackNoticeKind::Success: notice.expiresAtMs = nowMs + kNoticeSuccessMs; break;
        case PlaybackNoticeKind::Refusal: notice.expiresAtMs = nowMs + kNoticeRefusalMs; break;
        case PlaybackNoticeKind::Persistent: notice.expiresAtMs = 0; break;
    }
    // A refusal that offers recovery actions waits for the viewer's choice
    // instead of expiring into an empty screen.
    if (!notice.recoveryActions.empty()) notice.expiresAtMs = 0;
    noticeShownAtMs_ = nowMs;
    if (kind == PlaybackNoticeKind::Persistent || kind == PlaybackNoticeKind::Refusal) {
        crash::logError(kind == PlaybackNoticeKind::Persistent ? "notice_persistent"
                                                               : "notice_refusal",
                        reasonCode + " (" + notice.operationId + "): " + notice.text);
    }
    notice_ = std::move(notice);
    rebuildNoticeElement();
    SILO_EVENT(EventCode::UiPlaybackNotice,
               {.level = kind == PlaybackNoticeKind::Refusal ||
                                 kind == PlaybackNoticeKind::Persistent
                             ? Level::Warn
                             : Level::Info,
                .attempt = attempt_,
                .a = static_cast<std::int64_t>(reason),
                .b = static_cast<std::int64_t>(kind)});
}

void Application::expireNotice(ui::FrameTime now) {
    frameNowMs_ = frameTimeMs(now);
    if (!notice_ || notice_->expiresAtMs <= 0) return;
    if (frameNowMs_ >= notice_->expiresAtMs) dismissNotice();
}

void Application::dismissNotice() {
    notice_.reset();
    noticeRoot_ = ui::Element{};
}

void Application::resetNoticeTracking() {
    audioStatusRevision_ = 0;
    audioRefusalReported_ = false;
    audioRestorePending_ = false;
    audioRestorePreviousIndex_ = -1;
    audioAnnouncedRevision_ = 0;
    subtitleNoticeTarget_ = -2;
}

void Application::rebuildNoticeElement() {
    noticeRoot_ = ui::Element{};
    if (!notice_) return;
    const PlaybackNotice& notice = *notice_;
    noticeRoot_.id = std::string(kNoticeRootId);
    noticeRoot_.style.flow = ui::Flow::Column;
    const int side = (ui::theme::kCanvasWidth - kNoticeWidth) / 2;
    const int panelHeight = notice.recoveryActions.empty()
                                ? kNoticeHeight
                                : kNoticeHeight + kNoticeActionHeight;
    noticeRoot_.style.padding = ui::Insets{
        side, kNoticeTop, side,
        ui::theme::kCanvasHeight - kNoticeTop - panelHeight};
    ui::Element panel;
    panel.id = std::string(kNoticePanelId);
    panel.style.flow = ui::Flow::Column;
    panel.style.gap = kNoticeGap;
    panel.style.padding =
        ui::Insets{kNoticePadding, kNoticePadding, kNoticePadding, kNoticePadding};
    panel.style.width = ui::AxisSize{kNoticeWidth};
    panel.style.height = ui::AxisSize{panelHeight};
    panel.style.decoration = ui::Decoration::Glass;
    panel.style.background = ui::Rgb{24, 26, 34};
    panel.style.opacity = 220;
    panel.style.radius = 24;
    panel.style.borderColor = ui::Rgb{255, 255, 255};
    panel.style.borderAlpha = 44;
    panel.style.borderWidth = 1;
    ui::Element text;
    text.type = ui::ElementType::Label;
    text.id = std::string(kNoticeTextId);
    text.text = notice.text;
    text.focusable = false;
    text.style.height = ui::AxisSize{40};
    text.style.text = ui::theme::roleStyle(ui::TextRole::Body, 28);
    panel.children.push_back(std::move(text));
    ui::Element reason;
    reason.type = ui::ElementType::Label;
    reason.id = std::string(kNoticeReasonId);
    reason.text = notice.reasonCode;
    reason.focusable = false;
    reason.style.height = ui::AxisSize{28};
    reason.style.text = ui::theme::roleStyle(ui::TextRole::Caption, 20);
    reason.style.text.hidden = true; // diagnostic code stays in the debug projection
    panel.children.push_back(std::move(reason));
    if (!notice.recoveryActions.empty()) {
        // Passive labels, like the notice itself: the actions name what the
        // viewer can do next without entering the HUD's focus graph.
        std::string actions;
        for (const std::string& action : notice.recoveryActions) {
            if (!actions.empty()) actions += " / ";
            actions += action;
        }
        ui::Element actionsLabel;
        actionsLabel.type = ui::ElementType::Label;
        actionsLabel.id = std::string(kNoticeActionsId);
        actionsLabel.text = std::move(actions);
        actionsLabel.focusable = false;
        actionsLabel.style.height = ui::AxisSize{28};
        actionsLabel.style.text = ui::theme::roleStyle(ui::TextRole::Caption, 20);
        panel.children.push_back(std::move(actionsLabel));
    }
    noticeRoot_.children.push_back(std::move(panel));
    ui::solveLayout(noticeRoot_,
                    ui::LayoutConstraints{ui::theme::kCanvasWidth, ui::theme::kCanvasHeight});
}

void Application::publishProbeSummary() {
    ProbeSummary summary;
    summary.reported = true;
    summary.uri = pendingUri_;
    for (const player::StreamInfo& stream : probe_.streams) {
        switch (stream.kind) {
            case player::StreamKind::Video:
                if (!summary.videoCodec.empty()) break; // the first video track
                summary.videoCodec = stream.codecName;
                summary.width = stream.width;
                summary.height = stream.height;
                break;
            case player::StreamKind::Audio:
                ++summary.audioTracks;
                break;
            case player::StreamKind::Subtitle:
                ++summary.subtitleTracks;
                break;
            default:
                break;
        }
    }
    summary.chaptersKnown = probe_.chapters != nullptr;
    summary.chapterCount = probe_.chapters ? probe_.chapters->count() : 0;
    shell_->setProbeSummary(std::move(summary));
}

ShellRuntime::RouteFrame Application::paintFrame(ui::FrameTime now, ui::Rgb clear) {
    return shell_->paintFrame(now, clear);
}

int Application::subtitleLiftPx() const {
    return hud_ ? hud_->subtitleLiftPx() : 0;
}

ShellRuntime::RouteFrame Application::overlayFrame(ui::FrameTime now) {
    ShellRuntime::RouteFrame frame;
    const bool showUpNext = upNextActive_ && !recoverySheet_ && !resumePrompt_ &&
                            (!hud_ || (!hud_->visible() && !hud_->hasTopLayer()));
    const bool showSkip = showSkipSegmentOverlay();
    if (!recoverySheet_ && !resumePrompt_ && !hud_ && !notice_ && !showUpNext && !showSkip)
        return frame;
    painter_.beginFrame();
    ui::PaintContext context;
    context.engine = textEngine_;
    context.background = ui::theme::surface();
    if (recoverySheet_) {
        // The terminal recovery sheet is the interactive layer over the plane.
        context.focusedId = recoverySheet_->focusedId();
        const ui::PoseSource pose = [this, now](std::string_view id) {
            return recoverySheet_->pose(id, now);
        };
        context.pose = &pose;
        painter_.append(recoverySheet_->root(), context);
    } else if (resumePrompt_) {
        // The offer covers the plane: it is decided before anything plays.
        context.focusedId = resumePrompt_->focusedId();
        const ui::PoseSource pose = [this, now](std::string_view id) {
            return resumePrompt_->pose(id, now);
        };
        context.pose = &pose;
        painter_.append(resumePrompt_->root(), context);
    } else if (hud_) {
        context.focusedId = hud_->focusedId();
        const ui::PoseSource pose = [this, now](std::string_view id) {
            return hud_->pose(id, now);
        };
        context.pose = &pose;
        // appendTo() emits nothing at all while the chrome is hidden.
        hud_->appendTo(painter_, context);
        // The chapter list is its own overlay with its own focus.
        if (const ui::ChapterMenu* menu = hud_->chapterMenu()) {
            context.focusedId = menu->focusedId();
            const ui::PoseSource menuPose = [menu, now](std::string_view id) {
                return menu->pose(id, now);
            };
            context.pose = &menuPose;
            painter_.append(menu->root(), context);
        }
    }
    if (showUpNext && !upNextRoot_.children.empty()) {
        ui::PaintContext upNextContext;
        upNextContext.engine = textEngine_;
        upNextContext.focusedId = upNextFocusDismiss_ ? kUpNextDismissId : kUpNextPlayId;
        upNextContext.pose = nullptr;
        upNextContext.background = ui::Rgb{12, 16, 24};
        painter_.append(upNextRoot_, upNextContext);
    } else if (showSkip && !skipSegmentRoot_.children.empty()) {
        ui::PaintContext skipContext;
        skipContext.engine = textEngine_;
        skipContext.focusedId = kSkipSegmentBtnId;
        skipContext.pose = nullptr;
        skipContext.background = ui::Rgb{12, 16, 24};
        painter_.append(skipSegmentRoot_, skipContext);
    }
    if (notice_ && !recoverySheet_) {
        // The notice is the frame owner's own overlay: painted even while the
        // chrome is hidden, never focused and never in the HUD's graph.
        ui::PaintContext noticeContext;
        noticeContext.engine = textEngine_;
        noticeContext.focusedId = {};
        noticeContext.pose = nullptr;
        noticeContext.background = ui::theme::surfaceRaised();
        painter_.append(noticeRoot_, noticeContext);
    }
    const ui::UiFrame painted = painter_.finish();
    frame.rectangles.assign(painted.rectangles.begin(), painted.rectangles.end());
    frame.glyphs.assign(painted.glyphs.begin(), painted.glyphs.end());
    frame.textOk = painter_.textOk();
    frame.textError = painter_.textError();
    if (textEngine_ && hud_ && !recoverySheet_ && !resumePrompt_ && !showUpNext) {
        const auto layer = hud_->hasTopLayer() ? hud_->topLayerName()
                                               : hud_->visible() ? "transport"
                                               : showSkip ? "skip-segment" : "hidden";
        overlayTransition_.apply(frame, layer, now, true);
    } else {
        overlayTransition_ = {};
    }
    return frame;
}

bool Application::handleKey(ui::RemoteKey key, ui::FrameTime now) {
    const bool back = key == ui::RemoteKey::Back || key == ui::RemoteKey::LongPress;
    switch (phase_) {
        case Phase::Idle:
            return false; // the list underneath owns this key
        case Phase::AwaitingWindow:
            // Back cancels an open that is still waiting for its plane; every
            // other key keeps navigating the visible list.
            if (!back) return false;
            cancelPending("Cancelled");
            return true;
        case Phase::Probing:
            // The attempt owns the plane before it plays: Back dismisses the
            // top sheet, then the visible interactive HUD, then abandons the
            // attempt. A passive notice never consumes Back.
            if (!back) {
                applyKeyToPlayer(key, now);
            } else if (hud_ && (hud_->visible() || hud_->trackMenu() ||
                                hud_->chapterMenu() || hud_->subtitleOptions())) {
                applyKeyToPlayer(key, now);
            } else {
                cancelPending("Cancelled");
            }
            return true;
        case Phase::Deciding:
            return handleDecisionKey(key, now);
        case Phase::Playing:
            if (upNextActive_ && (!hud_ || (!hud_->visible() && !hud_->hasTopLayer())))
                return handleUpNextKey(key, now);
            if (handleSkipSegmentKey(key, now)) return true;
            applyKeyToPlayer(key, now);
            return true;
        case Phase::UpNextCountdown:
            return handleUpNextKey(key, now);
        case Phase::Recovering:
            if (recoverySheet_) {
                const ui::RecoverySheet::Choice choice = recoverySheet_->handleKey(key, now);
                if (choice != ui::RecoverySheet::Choice::None)
                    applyRecoveryChoice(choice, now);
            } else {
                applyRecoveryChoice(ui::RecoverySheet::Choice::Back, now);
            }
            return true;
    }
    return false;
}

void Application::applyKeyToPlayer(ui::RemoteKey key, ui::FrameTime now) {
    if (!hud_) return;
    // Back ordering lives in PlayerHud/phase handling: the top sheet, then the
    // interactive chrome, then leaving playback. A notice is passive and never
    // consumes Back; it goes away with the surface.
    syncSubtitleOptionsModel();
    const ui::PlayerHudModel model = currentHudModel();
    const ui::PlayerHud::Result result = hud_->handleKey(key, now);
    std::string error;
    switch (result.kind) {
        case ui::PlayerHud::Result::Kind::TogglePause: {
            const bool paused = model.paused;
            const bool ok = paused ? player_.resume(error) : player_.pause(error);
            if (!ok) {
                if (model.buffering) {
                    shell_->setSourceStatus("Buffering...");
                    return;
                }
                const std::string text = paused ? "Resume refused" : "Pause refused";
                shell_->setSourceStatus(text);
                publishNotice(PlaybackNoticeKind::Refusal,
                              paused ? PlaybackNoticeReason::ResumeRefused
                                     : PlaybackNoticeReason::PauseRefused,
                              paused ? "transport.resume" : "transport.pause", text, now);
            } else {
                presentedOverlay_.signature.clear(); // consume this frame's transport action
                shell_->setSourceStatus(paused ? "Playing" : "Paused");
            }
            return;
        }
        case ui::PlayerHud::Result::Kind::SeekTo: {
            // The chapter menu seeks by chapter: the index is what the session
            // records as requested, the target is only the jump it lands on.
            const int index = chapterIndexForTarget(result.positionNs);
            const bool ok = index >= 0 ? player_.seekChapter(index, error)
                                       : player_.seekTo(result.positionNs, error);
            if (!ok) {
                shell_->setSourceStatus("Seek refused");
                publishNotice(PlaybackNoticeKind::Refusal,
                              classifyCommon(PlaybackNoticeReason::SeekRefused, error), "seek",
                              error.empty() ? std::string("Seek refused")
                                            : "Seek refused: " + error,
                              now);
            }
            return;
        }
        case ui::PlayerHud::Result::Kind::SeekRelative: {
            const std::optional<std::int64_t> position = model.positionNs;
            if (!position) return;
            const auto end = model.durationNs.value_or(std::numeric_limits<std::int64_t>::max());
            if (end <= 0) return;
            const auto base = std::clamp(*position, std::int64_t{0}, end);
            const auto target = base + std::clamp(result.positionNs, -base, end - base);
            if (!player_.seekTo(target, error)) {
                shell_->setSourceStatus("Seek refused");
                publishNotice(PlaybackNoticeKind::Refusal,
                              classifyCommon(PlaybackNoticeReason::SeekRefused, error), "seek",
                              error.empty() ? std::string("Seek refused")
                                            : "Seek refused: " + error,
                              now);
            }
            return;
        }
        case ui::PlayerHud::Result::Kind::NextChapter:
        case ui::PlayerHud::Result::Kind::PrevChapter: {
            if (!chapters_ || !positionNs_ || !model.positionNs) return;
            const std::int64_t position = *positionNs_;
            const int index = result.kind == ui::PlayerHud::Result::Kind::NextChapter
                                  ? chapters_->nextIndex(position)
                                  : chapters_->prevIndex(position);
            if (index < 0 || (model.durationNs && chapters_->jumpTarget(index) >= *model.durationNs))
                return;
            requestedChapter_ = index;
            if (!player_.seekChapter(index, error)) {
                shell_->setSourceStatus("Chapter seek refused");
                publishNotice(
                    PlaybackNoticeKind::Refusal,
                    classifyCommon(PlaybackNoticeReason::ChapterSeekRefused, error),
                    "chapter.seek",
                    error.empty() ? std::string("Chapter seek refused")
                                  : "Chapter seek refused: " + error,
                    now);
            }
            return;
        }
        case ui::PlayerHud::Result::Kind::OpenChapterMenu:
            // The HUD owns the list; overlayFrame() paints it.
            return;
        case ui::PlayerHud::Result::Kind::OpenTrackMenu:
            // The menu is a mode of the chrome: the HUD owns its rows, focus
            // and dismissal, so the caller has nothing to apply here.
            return;
        case ui::PlayerHud::Result::Kind::AudioTrack: {
            // The session owns the switch: it qualifies the track and keeps the
            // one that was playing when it refuses. A refusal is named, never
            // turned into a silent substitute.
            const bool ok = player_.selectAudio && player_.selectAudio(result.streamIndex, error);
            if (!ok) {
                const std::string text = choiceRefused("Audio", error);
                shell_->setSourceStatus(text);
                publishNotice(PlaybackNoticeKind::Refusal, classifyAudioRefusal(error),
                              "audio.switch", text, now);
            }
            return;
        }
        case ui::PlayerHud::Result::Kind::SubtitleTrack: {
            const bool ok =
                player_.selectSubtitle && player_.selectSubtitle(result.streamIndex, error);
            if (!ok) {
                const std::string text = choiceRefused("Subtitles", error);
                shell_->setSourceStatus(text);
                publishNotice(PlaybackNoticeKind::Refusal,
                              classifyCommon(PlaybackNoticeReason::SubtitleRefused, error),
                              "subtitle.select", text, now);
            } else {
                subtitleNoticeTarget_ = result.streamIndex;
            }
            return;
        }
        case ui::PlayerHud::Result::Kind::SubtitlesOff: {
            const bool ok = player_.disableSubtitles && player_.disableSubtitles(error);
            if (!ok) {
                const std::string text = choiceRefused("Subtitles", error);
                shell_->setSourceStatus(text);
                publishNotice(PlaybackNoticeKind::Refusal,
                              classifyCommon(PlaybackNoticeReason::SubtitleRefused, error),
                              "subtitles.off", text, now);
            } else {
                subtitleNoticeTarget_ = -1;
            }
            return;
        }
        case ui::PlayerHud::Result::Kind::SubtitleSettings:
            // The HUD opened the options overlay from the Subtitles pane; the
            // values/capabilities are pushed every frame by syncSubtitleOptionsModel.
            syncSubtitleOptionsModel();
            return;
        case ui::PlayerHud::Result::Kind::SubtitleControlsChanged: {
            player::SubtitleControls next = result.subtitleControls;
            next.normalize();
            std::string error;
            bool ok = true;
            if (player_.applySubtitleControls)
                ok = player_.applySubtitleControls(next, error);
            if (!ok) {
                const std::string text =
                    error.empty() ? std::string("Subtitle controls refused")
                                  : "Subtitle controls refused: " + error;
                shell_->setSourceStatus(text);
                publishNotice(PlaybackNoticeKind::Refusal,
                              classifyCommon(PlaybackNoticeReason::SubtitleRefused, error),
                              "subtitle.controls", text, now);
            } else {
                subtitleControls_ = next;
                subtitleControlsSavePending_ = true;
                syncSubtitleOptionsModel();
                // Persist only once playback is observed and the chosen track is
                // proven applied; Reset keeps that track and clears only overrides.
                if (observedPlaying()) saveSubtitleControlsPreference(now);
            }
            return;
        }
        case ui::PlayerHud::Result::Kind::NextEpisode:
            advanceToNextEpisode(now);
            return;
        case ui::PlayerHud::Result::Kind::Back:
            // The HUD was hidden, so Back leaves playback. The attempt's teardown
            // runs on its own thread: Back returns now and the frame loop keeps
            // rendering while the media close and the unload finish.
            player_.stop("Stopped", error);
            finishAttempt();
            shell_->setSourceStatus(player_.stopping && player_.stopping() ? kStoppingStatus
                                                                          : "Stopped");
            return;
        case ui::PlayerHud::Result::Kind::None:
            return;
    }
}

void Application::beginAttempt(const WindowState& window, ui::FrameTime now) {
    crash::breadcrumb("app:beginAttempt");
    std::string error;
    // A different attempt begins: no notice from the previous film may survive.
    ++attempt_;
    recoverySheet_.reset();
    recoveryReason_ = player::TerminalReason::None;
    dismissNotice();
    resetNoticeTracking();
    resetPreferenceTracking();
    resetUpNextState();
    if (pendingDirectPlay_ && shell_)
        shell_->notifyPlaybackStarted(pendingDirectPlay_->itemId);
    subtitleControls_ = player::SubtitleControls{};
    subtitleControlsSavePending_ = false;
    crash::breadcrumb(pendingDirectPlay_ ? "app:before-openGrant" : "app:before-open");
    const PlayerBinding::OpenState state = pendingDirectPlay_
        ? (player_.openGrant
               ? player_.openGrant(pendingUri_, window.windowId, *pendingDirectPlay_, error)
               : (error = "direct-play binding has no production open path",
                  PlayerBinding::OpenState::Failed))
        : player_.open(pendingUri_, window.windowId, error);
    crash::breadcrumb("app:after-open");
    hud_.reset();
    resumePrompt_.reset();
    probe_ = ProbeFacts{};
    decisionStartNs_.reset();
    decisionAudioIndex_.reset();
    resumeOfferPending_ = false;
    startRefused_ = false;
    dvP7RawRoute_ = false;
    // A new attempt has proved nothing yet: the previous attempt's summary
    // must not describe it while the probe is still running.
    shell_->setProbeSummary(ProbeSummary{});
    chapters_.reset();
    requestedChapter_ = -1;
    resume_ = debugapi::ResumeState{};
    // The player now owns the surface: any unresolved/stale play intent (a
    // late grant for a superseded choice or a leftover staged open) is dropped.
    shell_->setPlayerSurfaceOwned(state != PlayerBinding::OpenState::Failed);
    pendingPlayGeneration_ = 0;
    if (state == PlayerBinding::OpenState::Failed) {
        SILO_EVENT(EventCode::SessionOpenFailed,
                   {.level = Level::Warn, .evidence = Evidence::Observed});
        if (pendingDirectPlay_) {
            std::string code = "DIRECT_PLAY_UNAVAILABLE";
            for (const char* prefix :
                 {"STRICT_GRANT_MEDIA_URL_MISMATCH", "STRICT_GRANT_INVALID_EXPECTATION",
                  "STRICT_GRANT_LENGTH_MISMATCH", "STRICT_GRANT_ETAG_MISMATCH",
                  "STRICT_GRANT_ENCODING_MISMATCH", "STRICT_GRANT_UNTRUSTED_REDIRECT",
                  "STRICT_GRANT_HTTP_412", "STRICT_GRANT_MEDIA_AUTH_REFUSED",
                  "STRICT_GRANT_RANGE_REFUSED", "DIRECT_PLAY_BYTES_UNVERIFIED",
                  "EDITION_CHANGED", "VALIDATOR_CHANGED", "LENGTH_CHANGED",
                  "REPRESENTATION_CHANGED", "EDITION_UNAVAILABLE"}) {
                if (error.find(prefix) != std::string::npos) {
                    code = prefix;
                    break;
                }
            }
            enterDirectPlayRecovery(code, error, now);
            return;
        }
        if (retryRequest_) {
            retryRequest_.reset();
            pendingIntent_ = media::PlayIntent::PlayDefault;
            pendingCheckpointNs_.reset();
            enterRetryMismatchRecovery("This version could not be opened; choose Versions or Back",
                                       now);
            return;
        }
        pendingUri_.clear();
        pendingDirectPlay_.reset();
        pendingIntent_ = media::PlayIntent::PlayDefault;
        pendingCheckpointNs_.reset();
        phase_ = Phase::Idle;
        shell_->setSourceStatus("Cannot play: " + error);
        return;
    }
    // The player owns the input from here: work admitted for the list is
    // cancelled instead of running against the player's screen.
    shell_->playerInputChanged();
    if (state == PlayerBinding::OpenState::Opened) {
        // A direct opened attempt still goes through the shared P7 gate before
        // any playback is admitted; the probe facts are read only for that.
        probe_ = player_.probe ? player_.probe() : ProbeFacts{};
        if (hasDolbyVisionProfile7EnhancementLayer() && !dvP7RawRouteAllowed_) {
            if (refuseUnverifiedDolbyVisionProfile7(now)) return;
        }
        phase_ = Phase::Playing;
        dvP7RawRoute_ = hasDolbyVisionProfile7EnhancementLayer() && dvP7RawRouteAllowed_;
        hud_ = std::make_unique<ui::PlayerHud>(currentHudModel(), now);
        return;
    }
    phase_ = state == PlayerBinding::OpenState::AwaitingStartDecision ? Phase::Deciding
                                                                     : Phase::Probing;
    if (phase_ == Phase::Deciding) {
        openDecision(now);
        return;
    }
    // Probing: the attempt owns the plane before it plays, so its chrome is up
    // while the inventory is still being read.
    hud_ = std::make_unique<ui::PlayerHud>(currentHudModel(), now);
}

void Application::openDecision(ui::FrameTime now) {
    hud_.reset(); // the decision replaces playback chrome with the offer
    probe_ = player_.probe ? player_.probe() : ProbeFacts{};
    publishProbeSummary();
    const ResumeFacts stored =
        player_.resumeFacts ? player_.resumeFacts(pendingUri_) : ResumeFacts{};
    resume_ = debugapi::ResumeState{};
    decisionStartNs_.reset();
    decisionAudioIndex_.reset();
    resumeOfferPending_ = false;
    evaluateTrackPreferences();
    // A remembered position is only meaningful for the resource this attempt
    // observed: an empty probe identity means nothing was identified (a source
    // that proved no identity), so no stored checkpoint is read or re-keyed
    // through it, and a different proved identity is not the stored resource.
    // The strengths must agree too: a record written under weak evidence is not
    // the same claim as a verified digest, even when the locator matches.
    const bool identityKnown = !stored.identity.empty() && !probe_.resourceIdentity.empty() &&
                               probe_.resourceIdentity == stored.identity &&
                               stored.identityStrength == probe_.identityStrength &&
                               probe_.identityStrength != media::IdentityStrength::Unknown;
    resume_.identityStrength = media::identityStrengthName(
        identityKnown ? probe_.identityStrength : media::IdentityStrength::Unknown);
    resume_.identityKnown = identityKnown;
    resume_.watched = stored.watched;
    phase_ = Phase::Deciding;
    // A Retry is bound to the immutable exact request captured at recovery:
    // the fresh attempt may only start when its probe proves that same
    // edition/representation/scope and identity. A mismatch or an unprovable
    // identity stays in recovery (Versions/Back), never swapping to B.
    if (retryRequest_) {
        const RetryRequest req = *retryRequest_;
        bool sameSource = false;
        bool sameEdition = false;
        if (req.directPlay) {
            const media::DirectPlayBinding& prior = *req.directPlay;
            sameSource = pendingDirectPlay_.has_value() &&
                         pendingDirectPlay_->scopeKey == prior.scopeKey &&
                         pendingDirectPlay_->itemId == prior.itemId &&
                         pendingDirectPlay_->editionId == prior.editionId &&
                         pendingDirectPlay_->representationId == prior.representationId &&
                         pendingDirectPlay_->byteLength == prior.byteLength &&
                         pendingDirectPlay_->strongEtag == prior.strongEtag &&
                         pendingDirectPlay_->contentEncoding == prior.contentEncoding;
            sameEdition = !probe_.resourceIdentity.empty() &&
                          probe_.resourceIdentity == prior.identityKey() &&
                          probe_.identityStrength != media::IdentityStrength::Unknown;
        } else {
            sameSource = pendingUri_ == req.uri && pendingSourceId_ == req.sourceId;
            sameEdition = !req.identity.empty() &&
                          req.identityStrength == media::IdentityStrength::Verified &&
                          !probe_.resourceIdentity.empty() &&
                          probe_.resourceIdentity == req.identity &&
                          probe_.identityStrength == req.identityStrength;
        }
        retryRequest_.reset();
        pendingIntent_ = media::PlayIntent::PlayDefault;
        pendingCheckpointNs_.reset();
        if (sameSource && sameEdition) {
            // The same verified bytes preserve stream indices. A live choice
            // can be more recent than the last successful preference write.
            if (req.audioIndex >= 0) {
                CandidateTrack candidate;
                if (candidateForStreamIndex(probe_, player::StreamKind::Audio, req.audioIndex,
                                            candidate))
                    decisionAudioIndex_ = req.audioIndex;
                else {
                    decisionAudioIndex_.reset();
                    audioChoiceOwed_ = true;
                }
            }
            decisionStartNs_ = req.positionNs;
            resumeOfferPending_ = false;
            resume_.decision = "resume";
            showStartDecision(now);
            return;
        }
        enterRetryMismatchRecovery("This version changed; choose Versions or Back", now);
        return;
    }
    const media::PlayIntent intent = pendingIntent_;
    const std::optional<std::int64_t> checkpoint = pendingCheckpointNs_;
    pendingIntent_ = media::PlayIntent::PlayDefault;
    pendingCheckpointNs_.reset();
    if (intent == media::PlayIntent::StartOver) {
        // Explicit Start Over from Detail: zero once, no second confirmation,
        // and no preemptive clearing of the stored history.
        decisionStartNs_ = 0;
        resumeOfferPending_ = false;
        resume_.decision = "startOver";
        showStartDecision(now);
        return;
    }
    if (intent == media::PlayIntent::StartAtChapter) {
        decisionStartNs_ = checkpoint.value_or(0);
        resumeOfferPending_ = false;
        resume_.decision = "chapter";
        showStartDecision(now);
        return;
    }
    if (intent == media::PlayIntent::ResumeExact) {
        const bool bytesMatch =
            identityKnown && probe_.identityStrength != media::IdentityStrength::Unknown;
        if (bytesMatch) {
            if (!stored.watched && stored.positionNs >= kResumeOfferMinNs) {
                // The exact edition bytes matched. Resume from the freshest
                // durable checkpoint so a concurrent scrobble tick or rounding
                // delta never trips a false EDITION_CHANGED recovery wall.
                decisionStartNs_ = stored.positionNs;
                resume_.offeredPositionNs = stored.positionNs;
                resumeOfferPending_ = false;
                resume_.decision = "resume";
                showStartDecision(now);
                return;
            }
            if (checkpoint && *checkpoint >= kResumeOfferMinNs) {
                decisionStartNs_ = *checkpoint;
                resume_.offeredPositionNs = *checkpoint;
                resumeOfferPending_ = false;
                resume_.decision = "resume";
                showStartDecision(now);
                return;
            }
            decisionStartNs_ = 0;
            resumeOfferPending_ = false;
            resume_.decision = "startOver";
            showStartDecision(now);
            return;
        }
        enterRetryMismatchRecovery("This version changed. Choose Versions or Back", now);
        return;
    }
    if (shouldOfferResume(identityKnown ? probe_.identityStrength
                                        : media::IdentityStrength::Unknown,
                          stored.watched, stored.positionNs)) {
        resume_.offeredPositionNs = stored.positionNs;
        resume_.decision = "pending";
        resumeOfferPending_ = true;
        showStartDecision(now);
        return;
    }
    // No offer: the start position is zero, and only an owed audio choice can
    // still hold the decision point open.
    showStartDecision(now);
}

std::string Application::audioDecisionLabel() const {
    if (!probe_.audioChoiceRequired && !audioChoiceOwed_) return {};
    if (decisionAudioIndex_) {
        for (const ui::TrackRow& row : trackMenuModel(ui::TrackMenuModel::Kind::Audio).rows) {
            if (row.streamIndex != *decisionAudioIndex_) continue;
            if (row.title.empty()) return "Audio: " + row.detail;
            return row.detail.empty() ? "Audio: " + row.title
                                      : "Audio: " + row.title + " - " + row.detail;
        }
    }
    return "Choose audio track...";
}

void Application::showAudioChooser(ui::FrameTime now) {
    resumePrompt_.reset();
    if (!hud_) {
        hud_ = std::make_unique<ui::PlayerHud>(currentHudModel(), now);
        hud_->setChapters(probe_.chapters);
    }
    hud_->setTrackModel(trackMenuModel(ui::TrackMenuModel::Kind::Audio));
    // The probe said a supported alternate exists, so the menu always opens on
    // a choosable row.
    hud_->openTrackMenu(ui::TrackMenuModel::Kind::Audio);
}

bool Application::hasDolbyVisionProfile7EnhancementLayer() const {
    for (const player::StreamInfo& stream : probe_.streams) {
        if (stream.kind != player::StreamKind::Video) continue;
        if (stream.hasDovi && stream.dovi.profile == 7 && stream.dovi.elPresent) return true;
    }
    return false;
}

bool Application::refuseUnverifiedDolbyVisionProfile7(ui::FrameTime now) {
    if (!hasDolbyVisionProfile7EnhancementLayer() || dvP7RawRouteAllowed_) return false;
    if (startRefused_) return true;
    startRefused_ = true;
    // The attempt must not stay open holding the producer or its plane while
    // the viewer decides: refuse and retire it now. Recovery is an interactive
    // sheet whose Versions action is offered only when the source really has a
    // reachable version list; a direct source offers only Back.
    const bool versionsAvailable =
        shell_ && shell_->hasVersionsForSource(pendingSourceId_, pendingUri_) &&
        (pendingDirectPlay_ || shell_->focusedId().starts_with("version-row-"));
    recoveryReason_ = player::TerminalReason::None;
    recoveryUri_ = pendingUri_;
    recoverySourceId_ = pendingSourceId_;
    recoveryIdentity_ = probe_.resourceIdentity;
    recoveryDirectPlayItemId_ = pendingDirectPlay_ ? pendingDirectPlay_->itemId : std::string();
    recoveryPositionNs_.reset();
    std::string stopError;
    if (player_.active && player_.active() && player_.stop) player_.stop("Refused", stopError);
    hud_.reset();
    resumePrompt_.reset();
    resumeOfferPending_ = false;
    resume_.offeredPositionNs.reset();
    resume_.decision = "refused";
    ui::RecoverySheet::Actions actions;
    actions.retry = false;
    actions.versions = versionsAvailable;
    actions.back = true;
    recoverySheet_ = std::make_unique<ui::RecoverySheet>(
        "Playback refused", kDolbyVisionP7RefusalText, "dolby_vision_profile7_unverified", now,
        actions);
    phase_ = Phase::Recovering;
    shell_->setSourceStatus(kDolbyVisionP7RefusalText);
    publishNotice(PlaybackNoticeKind::Refusal,
                  PlaybackNoticeReason::DolbyVisionProfile7Unverified,
                  "start.dolbyVisionProfile7", kDolbyVisionP7RefusalText, now,
                  versionsAvailable ? std::vector<std::string>{"Versions", "Back"}
                                    : std::vector<std::string>{"Back"});
    return true;
}

void Application::showStartDecision(ui::FrameTime now) {
    if (startRefused_) return;
    if (refuseUnverifiedDolbyVisionProfile7(now)) return;
    if (resumeOfferPending_) {
        hud_.reset();
        resumePrompt_ =
            std::make_unique<ui::ResumePrompt>(resume_.offeredPositionNs.value_or(0),
                                               probe_.identityStrength, now,
                                               audioDecisionLabel());
        return;
    }
    if (audioChoiceOwed_ && !decisionAudioIndex_) {
        showAudioChooser(now);
        // Name why the chooser is owed without an overlay notice: an inactive
        // track is never announced as if it had been applied.
        if (!audioChoiceReasonText_.empty()) shell_->setSourceStatus(audioChoiceReasonText_);
        return;
    }
    beginPlayback(decisionStartNs_.value_or(0), decisionAudioIndex_.value_or(-1), now);
}

bool Application::handleDecisionKey(ui::RemoteKey key, ui::FrameTime now) {
    if (resumePrompt_) {
        // Every key belongs to the offer while it is on screen: the remembered
        // position is only ever applied by the answer below.
        switch (resumePrompt_->handleKey(key, now)) {
            case ui::ResumePrompt::Choice::Resume:
                resume_.decision = "resume";
                decisionStartNs_ = resumePrompt_->positionNs();
                resumeOfferPending_ = false;
                showStartDecision(now);
                return true;
            case ui::ResumePrompt::Choice::StartOver:
                resume_.decision = "startOver";
                decisionStartNs_ = 0;
                resumeOfferPending_ = false;
                showStartDecision(now);
                return true;
            case ui::ResumePrompt::Choice::ChooseAudio:
                // The audio answer is taken first; the resume answer is still
                // owed, so the offer comes back with the chosen track named.
                showAudioChooser(now);
                return true;
            case ui::ResumePrompt::Choice::Cancel:
                resume_.decision = "cancel";
                cancelPending("Cancelled");
                return true;
            case ui::ResumePrompt::Choice::None:
                return true;
        }
        return true;
    }
    if (startRefused_) {
        // The refusal keeps the attempt open until the viewer leaves it; Back
        // returns to the prior screen (Detail keeps its version list).
        if (key == ui::RemoteKey::Back || key == ui::RemoteKey::LongPress) {
            resume_.decision = "cancel";
            cancelPending("Cancelled");
        }
        return true;
    }
    if (!hud_) return true;
    const bool hadTrackMenu = hud_->trackMenu() != nullptr;
    const ui::PlayerHud::Result result = hud_->handleKey(key, now);
    if (result.kind == ui::PlayerHud::Result::Kind::AudioTrack) {
        decisionAudioIndex_ = result.streamIndex;
        showStartDecision(now);
        return true;
    }
    if (result.kind == ui::PlayerHud::Result::Kind::Back) {
        // The chrome was already hidden, so this Back leaves the start decision.
        if (resumeOfferPending_)
            showStartDecision(now);
        else
            cancelPending("Cancelled");
        return true;
    }
    if (hadTrackMenu && !hud_->trackMenu()) {
        // The chooser closed without a choice (Back): the resume question, when
        // it is still owed, is the screen to return to; otherwise nothing else
        // may start, so the open is cancelled.
        if (resumeOfferPending_)
            showStartDecision(now);
        else
            cancelPending("Cancelled");
        return true;
    }
    // Any other key (hiding the visible chrome, revealing it, opening a sheet,
    // or moving inside an open one) belongs to the chrome and never cancels the
    // attempt behind it.
    return true;
}

void Application::beginPlayback(std::int64_t startNs, int audioIndex, ui::FrameTime now) {
    crash::breadcrumb("play:beginPlayback");
    std::string error;
    resumePrompt_.reset();
    if (refuseUnverifiedDolbyVisionProfile7(now)) return;
    const bool dvP7EnhancementLayer = hasDolbyVisionProfile7EnhancementLayer();
    if (player_.start && !player_.start(startNs, audioIndex, error)) {
        // The session keeps the resource open when it refuses a chosen track:
        // the chooser stays up with the refusal named, and no other track is
        // started in its place.
        if (audioPreferenceRestored_) {
            preferenceAudio_.restored = false;
            preferenceAudio_.reason = "start-refused";
            audioPreferenceRestored_ = false;
        }
        if ((probe_.audioChoiceRequired || audioChoiceOwed_) && player_.awaitingStart &&
            player_.awaitingStart()) {
            const std::string text = choiceRefused("Audio", error);
            shell_->setSourceStatus(text);
            publishNotice(PlaybackNoticeKind::Refusal, classifyAudioRefusal(error), "audio.start",
                          text, now);
            decisionAudioIndex_.reset();
            showStartDecision(now);
            return;
        }
        shell_->setSourceStatus("Cannot start: " + error);
        cancelPending("Cannot play: " + error);
        return;
    }
    phase_ = Phase::Playing;
    dvP7RawRoute_ = dvP7EnhancementLayer && dvP7RawRouteAllowed_;
    chapters_ = probe_.chapters;
    requestedChapter_ = -1;
    positionNs_.reset();
    hud_ = std::make_unique<ui::PlayerHud>(currentHudModel(), now);
    // The chapter list was published by the probe; the choosers still read
    // `probe_.streams`, which is where the restore matched the saved track.
    hud_->setChapters(chapters_);
    // TransportAccepted is not ObservedApplied: capture the choice now, but
    // wait for observed PLAYING before marking it applied, announcing restore
    // or writing it to durable storage.
    if (audioPreferenceRestored_ && audioIndex == restoredAudioIndex_) {
        pendingAudioPreference_.valid = true;
        pendingAudioPreference_.restored = true;
        pendingAudioPreference_.streamIndex = audioIndex;
    } else if (audioIndex >= 0) {
        audioPreferenceRestored_ = false;
        CandidateTrack candidate;
        if (candidateForStreamIndex(probe_, player::StreamKind::Audio, audioIndex, candidate) &&
            !pendingSourceId_.empty() && !probe_.resourceIdentity.empty() &&
            probe_.identityStrength == media::IdentityStrength::Verified) {
            uint64_t revision = 0;
            if (player_.audioSelection) revision = player_.audioSelection().revision;
            pendingAudioPreference_.valid = true;
            pendingAudioPreference_.restored = false;
            pendingAudioPreference_.streamIndex = audioIndex;
            pendingAudioPreference_.preference = makeStreamPreference(
                probe_, profileScope_, pendingSourceId_, probe_.resourceIdentity,
                probe_.identityStrength, media::TrackKind::Audio, candidate, revision);
        }
    }
    applyRestoredSubtitle(now);
    applyRestoredSubtitleControls();
}
int Application::chapterIndexForTarget(std::int64_t targetNs) const {
    if (!chapters_) return -1;
    for (int i = 0; i < chapters_->count(); ++i)
        if (chapters_->jumpTarget(i) == targetNs) return i;
    return -1;
}

ui::TrackMenuModel Application::trackMenuModel(ui::TrackMenuModel::Kind kind) const {
    const bool subtitles = kind == ui::TrackMenuModel::Kind::Subtitle;
    const player::StreamKind wanted =
        subtitles ? player::StreamKind::Subtitle : player::StreamKind::Audio;
    ui::TrackMenuModel model;
    model.kind = kind;
    for (std::size_t position = 0; position < probe_.streams.size(); ++position) {
        const player::StreamInfo& stream = probe_.streams[position];
        if (stream.kind != wanted) continue;
        ui::TrackRow row;
        row.streamIndex = stream.index;
        // The container's own name for the track, otherwise the language code
        // it stored: a display name the file did not carry is never invented.
        row.title = stream.title.empty() ? stream.language : stream.title;
        // The container's default flag is a row label, not a layout claim: the
        // viewer needs to know which track the file means by default before
        // choosing one by hand.
        if (stream.defaultTrack) row.title += " (default)";
        row.forced = stream.forced;
        row.hearingImpaired = stream.hearingImpaired;
        row.commentary = stream.commentary || stream.role == player::StreamRole::Commentary;
        if (stream.role == player::StreamRole::AudioDescription)
            row.title += " (audio description)";
        if (subtitles) {
            // Whether this build can decode a subtitle codec is the session's
            // verdict: it refuses with its own reason, so no row claims one.
            row.detail = stream.codecName;
        } else {
            const player::AudioRouteResult route = player::buildNativeAudioRoute(stream);
            // The probe has no layout name, only a channel count: the detail
            // line says "6 channels" instead of claiming a layout.
            const auto softwareCodecLabel = [](const std::string& src) -> std::string {
                if (src == "truehd") return "TrueHD → AC3";
                if (src == "flac") return "FLAC → AC3";
                if (src == "alac") return "ALAC → AC3";
                if (src == "vorbis") return "Vorbis → AC3";
                if (src.rfind("pcm_", 0) == 0) return "PCM → AC3";
                return src + " → AC3";
            };
            const std::string codec =
                route.route.wireCodec == "TRUEHD_EARC"
                    ? (route.route.immersiveAtmos ? std::string("TrueHD Atmos")
                                                  : std::string("TrueHD"))
                    : (route.route.softwareOutput
                           ? softwareCodecLabel(stream.codecName)
                           : (route.route.wireCodec.empty() ? stream.codecName
                                                            : route.route.wireCodec));
            const int displayChannels =
                route.route.softwareOutput
                    ? (stream.channels >= 6 ? 6 : (stream.channels > 0 ? stream.channels : 2))
                    : stream.channels;
            row.detail = ui::audioTrackDetail(
                codec,
                route.route.softwareOutput
                    ? std::string()
                    : alignedProbeValue(probe_.channelLayouts, position),
                displayChannels);
            row.supported = route.supported;
            row.refusalReason = route.reason;
        }
        if (!stream.title.empty() && !stream.language.empty() && stream.language != stream.title)
            row.detail += " · " + stream.language;
        model.rows.push_back(std::move(row));
    }
    const auto rowOf = [&model](int streamIndex) {
        for (int i = 0; i < static_cast<int>(model.rows.size()); ++i)
            if (model.rows[i].streamIndex == streamIndex) return i;
        return -1;
    };
    if (subtitles) {
        const player::SelectionResult selection =
            player_.subtitleSelection ? player_.subtitleSelection() : player::SelectionResult{};
        if (selection.appliedKnown) model.activeIndex = rowOf(selection.applied);
        // A selection the session admitted but has not applied yet.
        if (selection.appliedKnown && selection.requested >= 0 &&
            selection.requested != selection.applied && selection.error.empty())
            model.pendingIndex = rowOf(selection.requested);
    } else {
        const player::AudioSelectionResult selection =
            player_.audioSelection ? player_.audioSelection() : player::AudioSelectionResult{};
        model.activeIndex = rowOf(selection.activeIndex);
        if (selection.state == player::AudioSelectionState::Pending)
            model.pendingIndex = rowOf(selection.requestedIndex);
    }
    return model;
}

void Application::syncTrackModels(ui::FrameTime now) {
    if (!hud_) return;
    syncPendingAudioPreference(now);
    hud_->setTrackModel(trackMenuModel(ui::TrackMenuModel::Kind::Audio));
    hud_->setTrackModel(trackMenuModel(ui::TrackMenuModel::Kind::Subtitle));
    syncSubtitleOptionsModel();
    if (subtitleControlsSavePending_) saveSubtitleControlsPreference(now);
    // A subtitle choice is confirmed only when the session publishes it applied
    // and playback itself has been observed as advancing.
    if (subtitleNoticeTarget_ != -2 && player_.subtitleSelection) {
        const player::SelectionResult selection = player_.subtitleSelection();
        if (observedPlaying() && selection.appliedKnown &&
            selection.applied == subtitleNoticeTarget_) {
            const int target = subtitleNoticeTarget_;
            const bool off = target < 0;
            publishNotice(PlaybackNoticeKind::Success,
                          off ? PlaybackNoticeReason::SubtitlesOff
                              : PlaybackNoticeReason::SubtitlesApplied,
                          off ? "subtitles.off" : "subtitle.select",
                          off ? "Subtitles off" : "Subtitles selected", now);
            subtitleNoticeTarget_ = -2;
            // Proven applied: only now may this selection be remembered.
            if (!pendingSourceId_.empty() && !probe_.resourceIdentity.empty() &&
                probe_.identityStrength == media::IdentityStrength::Verified) {
                preferenceSubtitle_.kind = "subtitle";
                preferenceSubtitle_.sourceId = pendingSourceId_;
                preferenceSubtitle_.restored = false;
                preferenceSubtitle_.reason = "selection-applied";
                preferenceSubtitle_.applied = true;
                preferenceSubtitle_.explicitOff = off;
                if (off) {
                    preferenceSubtitle_.stableTrackId.reset();
                    saveTrackPreference(makeSubtitleOffPreference(
                        profileScope_, pendingSourceId_, probe_.resourceIdentity,
                        probe_.identityStrength, selection.revision));
                } else {
                    CandidateTrack candidate;
                    if (candidateForStreamIndex(probe_, player::StreamKind::Subtitle, target,
                                                candidate)) {
                        media::TrackPreference preference = makeStreamPreference(
                            probe_, profileScope_, pendingSourceId_, probe_.resourceIdentity,
                            probe_.identityStrength, media::TrackKind::Subtitle, candidate,
                            selection.revision);
                        attachSubtitleControls(preference);
                        preferenceSubtitle_.stableTrackId =
                            preference.stableTrackId.empty()
                                ? std::optional<std::string>{}
                                : std::optional<std::string>{preference.stableTrackId};
                        saveTrackPreference(std::move(preference));
                    }
                }
            }
        }
    }
    // A restored subtitle choice is announced only once the session proves it
    // active, never when it was merely decided.
    if (subtitleRestorePending_ && restoredSubtitleTarget_ && player_.subtitleSelection &&
        observedPlaying()) {
        const player::SelectionResult selection = player_.subtitleSelection();
        if (selection.appliedKnown && selection.applied == *restoredSubtitleTarget_) {
            subtitleRestorePending_ = false;
            preferenceSubtitle_.applied = true;
            notePreferenceRestored(false, now);
        } else if (selection.appliedKnown) {
            subtitleRestorePending_ = false;
            preferenceSubtitle_.restored = false;
            preferenceSubtitle_.reason = "restore-refused";
            publishNotice(PlaybackNoticeKind::Refusal,
                          classifyCommon(PlaybackNoticeReason::SubtitleRefused, selection.error),
                          "subtitle.restore", choiceRefused("Subtitles", selection.error), now);
        }
    }
    if (!player_.audioSelection) return;
    const player::AudioSelectionResult audio = player_.audioSelection();
    // Restoring is not restored: the notice says only what is known until the
    // rollback is observed proven.
    if (audio.state == player::AudioSelectionState::Restoring) {
        audioRestorePending_ = true;
        audioRestorePreviousIndex_ = audio.activeIndex;
        publishNotice(PlaybackNoticeKind::Info, PlaybackNoticeReason::AudioRestoring,
                      "audio.switch", "Audio did not start. Restoring previous track\xe2\x80\xa6",
                      now);
    }
    // The switch reloads the pipeline: the viewer is told the audio is changing
    // instead of being left with silence and no explanation, and told once per
    // transaction (its request identity, never the state alone).
    if (audio.state == player::AudioSelectionState::Pending) {
        if (audioStatusRevision_ != audio.revision) {
            audioStatusRevision_ = audio.revision;
            shell_->setSourceStatus("Switching audio\xe2\x80\xa6");
            publishNotice(PlaybackNoticeKind::Info, PlaybackNoticeReason::AudioSwitching,
                          "audio.switch", "Switching audio\xe2\x80\xa6", now);
        }
        return;
    }
    if (audioStatusRevision_ != 0 && audioStatusRevision_ == audio.revision) {
        audioStatusRevision_ = 0;
        if (audio.state == player::AudioSelectionState::Applied)
            shell_->setSourceStatus("Audio switched");
    }
    if (audio.state == player::AudioSelectionState::Applied) {
        // Success only from the observed fact: the session names the requested
        // stream as the track it is proven to decode.
        const bool proven = observedPlaying() && audio.requestedIndex >= 0 &&
                            audio.activeIndex == audio.requestedIndex;
        if (proven && audio.revision != audioAnnouncedRevision_) {
            audioAnnouncedRevision_ = audio.revision;
            publishNotice(PlaybackNoticeKind::Success, PlaybackNoticeReason::AudioSwitched,
                          "audio.switch", "Audio switched", now);
            // Proven applied: only now may this selection be remembered.
            CandidateTrack candidate;
            if (candidateForStreamIndex(probe_, player::StreamKind::Audio, audio.activeIndex,
                                        candidate) &&
                !pendingSourceId_.empty() && !probe_.resourceIdentity.empty() &&
                probe_.identityStrength == media::IdentityStrength::Verified) {
                const bool alreadyRestored = audioPreferenceRestored_ &&
                                             audio.activeIndex == restoredAudioIndex_ &&
                                             preferenceAudio_.applied.value_or(false);
                if (!alreadyRestored) {
                    audioPreferenceRestored_ = false;
                    media::TrackPreference preference = makeStreamPreference(
                        probe_, profileScope_, pendingSourceId_, probe_.resourceIdentity,
                        probe_.identityStrength, media::TrackKind::Audio, candidate,
                        audio.revision);
                    preferenceAudio_.kind = "audio";
                    preferenceAudio_.sourceId = pendingSourceId_;
                    preferenceAudio_.restored = false;
                    preferenceAudio_.reason = "selection-applied";
                    preferenceAudio_.explicitOff = false;
                    preferenceAudio_.applied = true;
                    preferenceAudio_.stableTrackId =
                        preference.stableTrackId.empty()
                            ? std::optional<std::string>{}
                            : std::optional<std::string>{preference.stableTrackId};
                    saveTrackPreference(std::move(preference));
                }
            }
        }
        audioRestorePending_ = false;
        audioRefusalReported_ = false;
        return;
    }
    if (audio.state == player::AudioSelectionState::Failed) {
        publishNotice(PlaybackNoticeKind::Persistent, PlaybackNoticeReason::AudioSwitchFailed,
                      "audio.switch",
                      audio.reason.empty() ? std::string("Audio switch failed")
                                           : "Audio switch failed: " + audio.reason,
                      now);
        audioRestorePending_ = false;
        audioRefusalReported_ = false;
        return;
    }
    // The audio switch is a transaction: one refused after admission keeps the
    // track that was playing, and the viewer hears why exactly once.
    if (audio.state != player::AudioSelectionState::Refused) {
        if (audio.state == player::AudioSelectionState::Idle) audioRestorePending_ = false;
        audioRefusalReported_ = false;
        return;
    }
    if (audioRefusalReported_) return;
    audioRefusalReported_ = true;
    const bool restoreProven = audioRestorePending_ && audio.activeIndex >= 0 &&
                               audio.activeIndex == audioRestorePreviousIndex_;
    const bool restoreUnproven = audioRestorePending_ && !restoreProven;
    audioRestorePending_ = false;
    shell_->setSourceStatus(choiceRefused("Audio", audio.reason));
    if (restoreUnproven) {
        publishNotice(PlaybackNoticeKind::Persistent,
                      PlaybackNoticeReason::AudioRestoreUnproven, "audio.switch",
                      "Audio switch failed: the previous track could not be restored", now);
        return;
    }
    std::string text = choiceRefused("Audio", audio.reason);
    if (restoreProven) text += "; previous track restored";
    publishNotice(PlaybackNoticeKind::Refusal, classifyAudioRefusal(audio.reason),
                  "audio.switch", text, now);
}

std::string Application::hudMenuName() const {
    if (recoverySheet_) return "recovery";
    if (!hud_) return "none";
    if (const ui::SubtitleOptions* options = hud_->subtitleOptions()) {
        (void)options;
        return "subtitle-options";
    }
    if (const ui::TrackMenu* tracks = hud_->trackMenu())
        return tracks->model().kind == ui::TrackMenuModel::Kind::Audio ? "audio" : "subtitles";
    if (hud_->chapterMenu()) return "chapters";
    return "none";
}

void Application::cancelPending(const std::string& status) {
    bool stopping = false;
    if (phase_ == Phase::Probing || phase_ == Phase::Playing || phase_ == Phase::Deciding) {
        std::string error;
        // A late probing result must not keep the plane. The teardown runs on
        // the attempt's own thread, so this returns without waiting for it.
        player_.stop(status, error);
        stopping = player_.stopping && player_.stopping();
        shell_->playerInputChanged();
    }
    shell_->setPlayerSurfaceOwned(false);
    pendingUri_.clear();
    pendingSourceId_.clear();
    pendingDirectPlay_.reset();
    pendingIntent_ = media::PlayIntent::PlayDefault;
    pendingCheckpointNs_.reset();
    pendingPlayGeneration_ = 0;
    retryRequest_.reset();
    hud_.reset();
    resumePrompt_.reset();
    chapters_.reset();
    requestedChapter_ = -1;
    decisionStartNs_.reset();
    decisionAudioIndex_.reset();
    resumeOfferPending_ = false;
    startRefused_ = false;
    clearRecovery();
    probe_ = ProbeFacts{};
    dismissNotice();
    resetNoticeTracking();
    resetUpNextState();
    // The decision belonged to the attempt that was cancelled: no attempt, no
    // resume fact.
    resume_ = debugapi::ResumeState{};
    phase_ = Phase::Idle;
    shell_->setSourceStatus(stopping ? kStoppingStatus : status);
}

void Application::finishAttempt() {
    hud_.reset();
    resumePrompt_.reset();
    clearRecovery();
    probe_ = ProbeFacts{};
    retryRequest_.reset();
    pendingIntent_ = media::PlayIntent::PlayDefault;
    pendingCheckpointNs_.reset();
    pendingPlayGeneration_ = 0;
    chapters_.reset();
    requestedChapter_ = -1;
    decisionStartNs_.reset();
    decisionAudioIndex_.reset();
    resumeOfferPending_ = false;
    startRefused_ = false;
    dismissNotice();
    resetNoticeTracking();
    resetUpNextState();
    // The attempt's resume facts describe a decision about it, never the list
    // underneath: a finished attempt publishes none.
    resume_ = debugapi::ResumeState{};
    phase_ = Phase::Idle;
    pendingUri_.clear();
    pendingSourceId_.clear();
    pendingDirectPlay_.reset();
    shell_->setPlayerSurfaceOwned(false);
    shell_->playerInputChanged();
}

bool Application::openSavedSource(const std::string& uri) {
    if (!player_.open || !shell_) return false;
    return shell_->openSavedSource(uri);
}

void Application::step(ui::FrameTime now, const WindowState& window) {
    lastWindow_ = window;
    // A notice expires on the frame boundary; no timer thread owns it.
    expireNotice(now);
    // One bounded batch for both input sources, applied on this thread.
    shell_->step(now);
    switch (phase_) {
        case Phase::Idle: {
            if (!player_.open) break; // no playback route (headless shell)
            const auto open = shell_->takePendingPlay();
            if (!open) break;
            pendingUri_ = open->source.uri;
            pendingSourceId_ = open->source.sourceId.empty()
                                   ? media::sourceIdFor(open->source.uri)
                                   : open->source.sourceId;
            pendingDirectPlay_ = open->source.directPlay;
            pendingIntent_ = open->intent;
            pendingCheckpointNs_ = open->checkpointNs;
            pendingPlayGeneration_ = open->generation;
            if (pendingIntent_ != media::PlayIntent::RetryExact) retryRequest_.reset();
            pendingAt_ = now;
            phase_ = Phase::AwaitingWindow;
            // A signed link's path can carry credentials: status text is
            // diagnostics, so it only ever shows the redacted form.
            shell_->setSourceStatus(
                kOpening + (pendingDirectPlay_ && !pendingDirectPlay_->displayTitle.empty()
                                ? pendingDirectPlay_->displayTitle
                                : pendingDirectPlay_ ? std::string("Ether direct play")
                                                     : media::redactUri(pendingUri_)));
            [[fallthrough]]; // the plane may already be exported this frame
        }
        case Phase::AwaitingWindow: {
            // The list stays navigable while the plane is missing: a newer open
            // request replaces the waiting one instead of starting a second
            // attempt after this one (a stale request would reopen on return).
            if (const auto open = shell_->takePendingPlay()) {
                pendingUri_ = open->source.uri;
                pendingSourceId_ = open->source.sourceId.empty()
                                       ? media::sourceIdFor(open->source.uri)
                                       : open->source.sourceId;
                pendingDirectPlay_ = open->source.directPlay;
                pendingIntent_ = open->intent;
                pendingCheckpointNs_ = open->checkpointNs;
                pendingPlayGeneration_ = open->generation;
                if (pendingIntent_ != media::PlayIntent::RetryExact) retryRequest_.reset();
                pendingAt_ = now;
                shell_->setSourceStatus(
                    kOpening + (pendingDirectPlay_ && !pendingDirectPlay_->displayTitle.empty()
                                    ? pendingDirectPlay_->displayTitle
                                    : pendingDirectPlay_ ? std::string("Ether direct play")
                                                         : media::redactUri(pendingUri_)));
            } else if (pendingPlayGeneration_ != 0 &&
                       !shell_->isPlayIntentCurrent(pendingPlayGeneration_)) {
                // A newer choice/Back superseded this waiting intent before an
                // attempt began: no staged open may fire later.
                pendingUri_.clear();
                pendingSourceId_.clear();
                pendingDirectPlay_.reset();
                pendingIntent_ = media::PlayIntent::PlayDefault;
                pendingCheckpointNs_.reset();
                pendingPlayGeneration_ = 0;
                phase_ = Phase::Idle;
                shell_->playerInputChanged();
                break;
            }
            if (!window.ready || window.windowId.empty()) {
                const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(
                    now - pendingAt_);
                if (waited.count() < kWindowReadyTimeoutMs) break; // Back stays serviceable
                shell_->setSourceStatus("Cannot play: no video plane");
                // The window never appeared: a measured wait, not a message.
                SILO_EVENT(EventCode::UiOpenTimedOut,
                           {.level = Level::Warn,
                            .evidence = Evidence::Observed,
                            .a = kWindowReadyTimeoutMs});
                pendingUri_.clear();
                pendingSourceId_.clear();
                pendingDirectPlay_.reset();
                phase_ = Phase::Idle;
                break;
            }
            beginAttempt(window, now);
            break;
        }
        case Phase::Probing: {
            std::string error;
            const PlayerBinding::OpenState state = player_.poll(error);
            if (state == PlayerBinding::OpenState::Probing) break;
            if (state == PlayerBinding::OpenState::Failed) {
                SILO_EVENT(EventCode::SessionOpenFailed,
                           {.level = Level::Warn, .evidence = Evidence::Observed});
                std::string dpCode;
                std::string dpDetail;
                if (pendingDirectPlay_ && directPlayFailure(dpCode, dpDetail)) {
                    enterDirectPlayRecovery(dpCode, dpDetail, now);
                    break;
                }
                shell_->setSourceStatus("Cannot play: " + error);
                finishAttempt();
                break;
            }
            if (state == PlayerBinding::OpenState::AwaitingStartDecision) {
                openDecision(now);
                break;
            }
            probe_ = player_.probe ? player_.probe() : ProbeFacts{};
            if (hasDolbyVisionProfile7EnhancementLayer() && !dvP7RawRouteAllowed_) {
                if (refuseUnverifiedDolbyVisionProfile7(now)) break;
            }
            phase_ = Phase::Playing;
            dvP7RawRoute_ = hasDolbyVisionProfile7EnhancementLayer() && dvP7RawRouteAllowed_;
            hud_ = std::make_unique<ui::PlayerHud>(currentHudModel(), now);
            break;
        }
        case Phase::Deciding:
            // Nothing advances until the viewer answers the offer.
            break;
        case Phase::Playing: {
            const player::TerminalReason terminal = currentTerminalReason();
            if (terminal != player::TerminalReason::None) {
                enterRecovery(terminal, now);
                break;
            }
            // An attempt can end on its own (natural end, failure): the
            // retained evidence must stay answerable after the plane is gone.
            if (!player_.active()) {
                std::string dpCode;
                std::string dpDetail;
                if (pendingDirectPlay_ && directPlayFailure(dpCode, dpDetail)) {
                    enterDirectPlayRecovery(dpCode, dpDetail, now);
                } else {
                    const auto externalMarkers =
                        shell_ ? shell_->markersForPlayback() : std::vector<ether::SkipMarker>{};
                    const auto effectiveEnd = effectiveEndPositionNs(
                        chapters_.get(), lastObservedDurationNs_, &externalMarkers);
                    const bool reachedNaturalEnd =
                        upNextActive_ ||
                        (effectiveEnd.has_value() && lastObservedPositionNs_ >= *effectiveEnd) ||
                        (!effectiveEnd.has_value() && lastObservedDurationNs_ > 0 &&
                         lastObservedPositionNs_ >= lastObservedDurationNs_ * 85 / 100) ||
                        (lastObservedDurationNs_ <= 0 && observedPlaying());
                    if (reachedNaturalEnd && !upNextDismissed_ && shell_ &&
                        shell_->nextEpisodeForPlayback()) {
                        hud_.reset();
                        phase_ = Phase::UpNextCountdown;
                        if (!upNextActive_) activateUpNext(now);
                        else upNextLastTick_ = now;
                    } else {
                        finishAttempt();
                    }
                }
            }
            break;
        }
        case Phase::UpNextCountdown: {
            updateUpNextOverlay(now, false);
            break;
        }
        case Phase::Recovering:
            break;
    }
    // The HUD follows the observed attempt every frame; a key is the only
    // activity, so this is what auto-hides idle chrome. The chapter list rides
    // setChapters() once, so this per-frame update never copies it.
    if (hud_ && (phase_ == Phase::Playing || phase_ == Phase::Probing)) {
        const ui::PlayerHudModel model = currentHudModel();
        positionNs_ = model.positionNs;
        if (model.positionNs) lastObservedPositionNs_ = *model.positionNs;
        if (model.durationNs) lastObservedDurationNs_ = *model.durationNs;
        ui::HudPlaybackState state;
        state.title = model.title;
        state.positionNs = model.positionNs;
        state.durationNs = model.durationNs;
        state.paused = model.paused;
        state.buffering = model.buffering;
        state.chapterName = model.chapterName;
        state.nextEpisodeLabel = model.nextEpisodeLabel;
        state.streamBadge = model.streamBadge;
        hud_->updatePlayback(state, now);
        // The choosers follow the session's own selection facts every frame.
        syncTrackModels(now);
        if (phase_ == Phase::Playing && model.positionNs && model.durationNs &&
            *model.durationNs > 0) {
            const std::int64_t pos = *model.positionNs;
            const std::int64_t dur = *model.durationNs;
            const auto externalMarkers =
                shell_ ? shell_->markersForPlayback() : std::vector<ether::SkipMarker>{};
            const auto effectiveEnd =
                effectiveEndPositionNs(chapters_.get(), dur, &externalMarkers);
            const std::int64_t prewarmThresholdNs =
                effectiveEnd.has_value()
                    ? std::max<std::int64_t>(0, *effectiveEnd - 30'000'000'000LL)
                    : (dur * 85 / 100);
            if (!upNextPrewarmed_ && pos >= prewarmThresholdNs && shell_) {
                upNextPrewarmed_ = true;
                shell_->prewarmNextEpisode();
            }
            const bool inEffectiveEnd =
                effectiveEnd.has_value()
                    ? (pos >= *effectiveEnd)
                    : (pos >= dur * 85 / 100 && isCreditsChapter(model.chapterName));
            if (!upNextActive_ && !upNextDismissed_ && inEffectiveEnd && shell_ &&
                shell_->nextEpisodeForPlayback()) {
                activateUpNext(now);
            }
            if (upNextActive_) updateUpNextOverlay(now, model.paused);
            updateSkipSegment(pos, dur);
        }
    }
    publishPresentedOverlay();
    const bool ownsSurface = phase_ == Phase::Probing || phase_ == Phase::Deciding ||
                             phase_ == Phase::Playing || phase_ == Phase::UpNextCountdown ||
                             phase_ == Phase::Recovering;
    snapshot_.playerOwnsSurface = ownsSurface;
    const std::int64_t nowMs = frameTimeMs(now);
    const bool structuralChange =
        phase_ != lastSnapshotPhase_ ||
        presentedOverlay_.revision != lastSnapshotOverlayRev_ ||
        (!ownsSurface && shell_->route() != lastSnapshotShellRoute_);
    const bool focusChanged =
        !ownsSurface && shell_->focusedId() != lastSnapshotShellFocus_;
    const bool focusDue =
        focusChanged && (snapshotThrottleMs_ <= 0 || lastSnapshotMs_ < 0 ||
                         nowMs - lastSnapshotMs_ >= 200);
    if (snapshotThrottleMs_ <= 0 || structuralChange || focusDue || lastSnapshotMs_ < 0 ||
        nowMs - lastSnapshotMs_ >= snapshotThrottleMs_) {
        refreshSnapshot();
        lastSnapshotMs_ = nowMs;
        lastSnapshotPhase_ = phase_;
        lastSnapshotOverlayRev_ = presentedOverlay_.revision;
        lastSnapshotShellRoute_ = shell_->route();
        lastSnapshotShellFocus_ = shell_->focusedId();
    }
}

void Application::refreshSnapshot() {
    const bool ownsSurface = phase_ == Phase::Probing || phase_ == Phase::Deciding ||
                             phase_ == Phase::Playing || phase_ == Phase::UpNextCountdown ||
                             phase_ == Phase::Recovering;
    // When the player owns the surface, skip walking/redacting the hidden Home
    // tree (we replace elements with the overlay tree below) and skip building
    // ShellRuntime's fallback player JSON if player_.evidence() will overwrite it.
    const bool shellIncludePlayer =
        stateProjectionEnabled_ && !(ownsSurface && static_cast<bool>(player_.evidence));
    snapshot_.state = shell_->snapshot(0, 0, shellIncludePlayer, !ownsSurface);
    if (stateProjectionEnabled_ && player_.evidence) {
        const std::string evidence = player_.evidence();
        // Retained on purpose: a terminal record must still answer after the
        // attempt is gone, so the last non-empty evidence is never cleared.
        // The live notice is attached to the player JSON every frame so its
        // age and null-when-none state are the frame owner's own facts.
        if (!evidence.empty()) {
            std::optional<NoticeEvidence> noticeEvidence;
            if (notice_) {
                NoticeEvidence projected;
                projected.kind = playbackNoticeKindName(notice_->kind);
                projected.reasonCode = notice_->reasonCode;
                projected.operationId = notice_->operationId;
                projected.attempt = notice_->attempt;
                projected.ageMs = std::max<std::int64_t>(0, frameNowMs_ - noticeShownAtMs_);
                projected.recoveryActions = notice_->recoveryActions;
                noticeEvidence = std::move(projected);
            }
            std::string playerJson = withPreferenceEvidence(
                playbackEvidenceWithNotice(evidence, noticeEvidence), preferenceAudio_,
                preferenceSubtitle_);
            if (recoveryReason_ != player::TerminalReason::None) {
                // The application's typed terminal recovery is visible in the
                // player JSON even when a stub binding did not publish it.
                nlohmann::json parsed = nlohmann::json::parse(playerJson, nullptr, false);
                if (!parsed.is_discarded() && parsed.is_object()) {
                    if (!parsed.contains("session") || !parsed["session"].is_object())
                        parsed["session"] = nlohmann::json::object();
                    parsed["session"]["terminalReason"] =
                        player::terminalReasonName(recoveryReason_);
                    parsed["session"]["recoveryActions"] = nlohmann::json::array(
                        {"Retry", "Versions", "Back"});
                    playerJson =
                        parsed.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
                }
            }
            if (dvP7RawRoute_) {
                // Developer diagnostics: the original Profile 7 route was taken
                // only because the explicit opt-in flag was set.
                nlohmann::json parsed = nlohmann::json::parse(playerJson, nullptr, false);
                if (!parsed.is_discarded() && parsed.is_object()) {
                    if (!parsed.contains("video") || !parsed["video"].is_object())
                        parsed["video"] = nlohmann::json::object();
                    parsed["video"]["dolbyVisionProfile7Raw"] = true;
                    parsed["video"]["dolbyVisionProfile7RawFlag"] = kDolbyVisionP7RawFlag;
                    playerJson =
                        parsed.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
                }
            }
            if (shellIncludePlayer && !snapshot_.state.player.empty()) {
                nlohmann::json shellPlayer =
                    nlohmann::json::parse(snapshot_.state.player, nullptr, false);
                nlohmann::json merged = nlohmann::json::parse(playerJson, nullptr, false);
                if (!shellPlayer.is_discarded() && shellPlayer.is_object() &&
                    shellPlayer.contains("catalogue") && !merged.is_discarded() &&
                    merged.is_object()) {
                    merged["catalogue"] = shellPlayer["catalogue"];
                    playerJson =
                        merged.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
                }
            }
            snapshot_.state.player = std::move(playerJson);
        }
    }
    // Resume facts belong to the attempt that is being decided, never to the
    // list underneath; both are cleared when no attempt exists.
    snapshot_.state.resume = resume_;
    snapshot_.state.ui.hudVisible = hud_ && hud_->visible();
    snapshot_.state.ui.hudMenu = hudMenuName();
    if (chapters_ && !chapters_->empty()) {
        debugapi::ChapterState chapter;
        chapter.count = chapters_->count();
        if (positionNs_) chapter.currentIndex = chapters_->currentIndex(*positionNs_);
        if (requestedChapter_ >= 0) chapter.requestedIndex = requestedChapter_;
        snapshot_.state.ui.chapter = chapter;
    }
    snapshot_.playerOwnsSurface = phase_ == Phase::Probing || phase_ == Phase::Deciding ||
                                  phase_ == Phase::Playing || phase_ == Phase::UpNextCountdown ||
                                  phase_ == Phase::Recovering;
    if (!snapshot_.playerOwnsSurface) return;
    snapshot_.state.ui.topLayer = "none";
    snapshot_.state.ui.topLayerFocus.clear();
    // The player owns the surface, so the elements of the screen underneath are
    // not what a device script can see or reach: publish the overlay's own tree.
    snapshot_.state.elements.clear();
    if (recoverySheet_) {
        debugapi::appendElementTree(recoverySheet_->root(), snapshot_.state.elements);
    } else if (resumePrompt_) {
        debugapi::appendElementTree(resumePrompt_->root(), snapshot_.state.elements);
    } else if (phase_ == Phase::UpNextCountdown ||
               (upNextActive_ && (!hud_ || (!hud_->visible() && !hud_->hasTopLayer())))) {
        debugapi::appendElementTree(upNextRoot_, snapshot_.state.elements);
    } else if (showSkipSegmentOverlay()) {
        debugapi::appendElementTree(skipSegmentRoot_, snapshot_.state.elements);
    } else if (hud_) {
        debugapi::appendElementTree(hud_->root(), snapshot_.state.elements);
        if (const ui::ChapterMenu* menu = hud_->chapterMenu())
            debugapi::appendElementTree(menu->root(), snapshot_.state.elements);
        if (const ui::TrackMenu* menu = hud_->trackMenu())
            debugapi::appendElementTree(menu->root(), snapshot_.state.elements);
        if (const ui::SubtitleOptions* options = hud_->subtitleOptions())
            debugapi::appendElementTree(options->root(), snapshot_.state.elements);
    }
    // The notice is part of the overlay the viewer sees, whether or not the
    // chrome is currently visible.
    if (notice_) debugapi::appendElementTree(noticeRoot_, snapshot_.state.elements);
    snapshot_.state.route = "player";
    // "resume" is the resume question, "audio" the start decision's chooser:
    // both are decisions in which nothing plays yet.
    snapshot_.state.state = phase_ == Phase::Recovering ? "recovery"
                            : phase_ != Phase::Deciding   ? "player"
                            : startRefused_               ? "refused"
                            : resumePrompt_               ? "resume"
                                                          : "audio";
    if (recoverySheet_) {
        snapshot_.state.focusedElement = recoverySheet_->focusedId();
        snapshot_.state.ui.topLayer = "recovery";
        snapshot_.state.ui.topLayerFocus = recoverySheet_->focusedId();
    } else if (resumePrompt_) {
        snapshot_.state.focusedElement = resumePrompt_->focusedId();
        snapshot_.state.ui.topLayer = "resume";
        snapshot_.state.ui.topLayerFocus = resumePrompt_->focusedId();
    } else if (phase_ == Phase::UpNextCountdown ||
               (upNextActive_ && (!hud_ || (!hud_->visible() && !hud_->hasTopLayer())))) {
        snapshot_.state.focusedElement =
            upNextFocusDismiss_ ? std::string(kUpNextDismissId) : std::string(kUpNextPlayId);
        snapshot_.state.ui.topLayer = "up-next";
        snapshot_.state.ui.topLayerFocus = snapshot_.state.focusedElement;
    } else if (showSkipSegmentOverlay()) {
        snapshot_.state.focusedElement = std::string(kSkipSegmentBtnId);
        snapshot_.state.ui.topLayer = "skip-segment";
        snapshot_.state.ui.topLayerFocus = snapshot_.state.focusedElement;
    } else if (hud_ && hud_->hasTopLayer()) {
        snapshot_.state.focusedElement = hud_->activeFocusedId();
        snapshot_.state.ui.topLayer = hud_->topLayerName();
        snapshot_.state.ui.topLayerFocus = hud_->activeFocusedId();
    } else if (hud_ && hud_->visible()) {
        snapshot_.state.focusedElement = hud_->activeFocusedId();
        snapshot_.state.ui.topLayer = "hud";
        snapshot_.state.ui.topLayerFocus = snapshot_.state.focusedElement;
    } else {
        snapshot_.state.focusedElement.clear();
    }
}

} // namespace platform
