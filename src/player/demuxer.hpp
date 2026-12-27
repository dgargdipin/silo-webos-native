#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <vector>

#include "media/media_source.hpp" // media::IdentityStrength
#include "player/packet_queue.hpp"
#include "player/range_avio.hpp"

namespace player {

// Dolby Vision configuration parsed from AV_PKT_DATA_DOVI_CONF
// (AVDOVIDecoderConfigurationRecord, libavutil/dovi_meta.h).
struct DoviConfig {
    int profile = -1;          // dv_profile
    int level = 0;             // dv_level
    bool blPresent = false;    // base layer present
    bool elPresent = false;    // enhancement layer present (dual track)
    bool rpuPresent = false;   // RPU metadata present
    int blSignalCompatibilityId = -1; // 1 = HDR10 base, 4 = HLG base, 0 = DV-only
};
DoviConfig parseDoviConfig(const uint8_t* data, size_t size);

// What the DV record allows us to play. None = ambiguous/unsupported
// (never signal DV); Native = DV with a usable base layer; DvOnly =
// DV-only picture (P5, P10.0) with no HDR10/HLG fallback.
enum class DoviRoute { None, Native, DvOnly };
DoviRoute classifyDovi(const DoviConfig& dv, const std::string& codecName, int videoTracks);

// How a track is meant to be used, derived from the container dispositions so
// the audio/subtitle chooser can rank the main programme first. A flagged
// track must never outrank the programme (an E-AC3 commentary track otherwise
// beats a lower-ranked main track).
enum class StreamRole { Main, Commentary, AudioDescription, HearingImpaired };
// Precedence when a track carries several flags: commentary first, because that
// is the difference the chooser must surface. A visual-impaired track is an
// audio description of the picture, never the programme.
inline StreamRole classifyStreamRole(bool commentary, bool hearingImpaired,
                                     bool visualImpaired = false) {
    if (commentary) return StreamRole::Commentary;
    if (visualImpaired) return StreamRole::AudioDescription;
    if (hearingImpaired) return StreamRole::HearingImpaired;
    return StreamRole::Main;
}

struct StreamInfo {
    int index = -1;
    StreamKind kind = StreamKind::Unknown;
    // A video stream whose only content is artwork stored in the container
    // (AV_DISPOSITION_ATTACHED_PIC, e.g. an MP4 cover image). It is inventory,
    // never media: it has no timeline and no packets, so its kind is Unknown
    // and it can neither be routed nor counted as a second video track.
    bool attachedPic = false;
    std::string codecName; // FFmpeg name, e.g. "h264", "aac", "ass", "subrip"
    std::string codecTag; // fourcc from codecpar.codec_tag, e.g. "dvhe"/"dvh1"/"hvc1"
    int width = 0;
    int height = 0;
    int fpsRate = 0;  // effective fps numerator (videoFpsValue for load esInfo)
    int fpsScale = 0; // effective fps denominator
    int sampleRate = 0;
    int profile = 0; // codecpar profile (e.g. AAC LC = 1)
    int channels = 0;
    int64_t durationNs = 0;
    std::vector<uint8_t> extradata; // codecpar extradata (for Annex-B bsf)
    DoviConfig dovi;               // profile/layer flags (profile -1 = none)
    bool hasDovi = false;
    // A DOVI side-data record was present but unparseable: the container
    // declares Dolby Vision without a usable configuration. Routing it as
    // plain HEVC/AV1 would drop the declaration, so it is refused explicitly.
    bool doviRecordMalformed = false;
    // Colour description (BT601/BT709/BT2020..., SMPTE2084=16 PQ, ARIB_STD_B67=18 HLG)
    int colorPrimaries = 2;  // AVCOL_PRI_UNSPECIFIED
    int colorTransfer = 2;   // AVCOL_TRC_UNSPECIFIED
    int colorSpace = 2;      // AVCOL_SPC_UNSPECIFIED
    int colorRange = 0;      // AVCOL_RANGE_UNSPECIFIED (1 = JPEG/full)
    // Mastering display (CTA-861.3), pre-scaled like Kodi's sei payload:
    // primaries x50000 in gbr order [0]=G [1]=B [2]=R as stored by FFmpeg;
    // luminance x10000.
    bool hasMasteringPrimaries = false;
    bool hasMasteringLuminance = false;
    int primX[3] = {0, 0, 0};
    int primY[3] = {0, 0, 0};
    int whiteX = 0, whiteY = 0;
    int minLuminanceX10000 = 0, maxLuminanceX10000 = 0;
    bool hasContentLight = false;
    int maxCLL = 0, maxFALL = 0;
    // Container track metadata the chooser displays and ranks by. `language`
    // is the ISO 639 code exactly as stored ("eng", "en"; empty when the
    // container has none), `title` the track name.
    std::string language;
    std::string title;
    bool defaultTrack = false;    // AV_DISPOSITION_DEFAULT
    bool forced = false;          // AV_DISPOSITION_FORCED
    bool commentary = false;      // AV_DISPOSITION_COMMENT
    bool hearingImpaired = false; // AV_DISPOSITION_HEARING_IMPAIRED
    bool visualImpaired = false;  // AV_DISPOSITION_VISUAL_IMPAIRED (audio description)
    StreamRole role = StreamRole::Main;
};

// The attempt's own time origin. A container starts its timeline wherever its
// multiplexer put it (an MPEG-TS service carries its PTS at any value, and a
// source whose first PTS is negative is legal), while duration is elapsed time.
// Everything this player publishes as a position — viewer position, chapters,
// resume checkpoints and subtitle cues — is therefore elapsed from the attempt's
// origin, and the container's absolute values stay at this demux boundary. Conversions are checked: an unrepresentable value is refused instead
// of being silently truncated into a wrong position.
struct TimeOrigin {
    int64_t ns = 0;        // container timestamp the elapsed timeline starts at
    bool known = false;    // the container declared an origin (else elapsed == container)
    bool negative = false; // the source starts before zero: normalised, never clamped
    // Container timestamp -> elapsed movie nanoseconds.
    bool toElapsed(int64_t containerNs, int64_t& elapsedNs) const {
        if (!known) {
            elapsedNs = containerNs;
            return true;
        }
        return !__builtin_sub_overflow(containerNs, ns, &elapsedNs);
    }
    // Elapsed movie nanoseconds -> container timestamp. Exact inverse of
    // toElapsed for every value toElapsed accepts.
    bool toContainer(int64_t elapsedNs, int64_t& containerNs) const {
        if (!known) {
            containerNs = elapsedNs;
            return true;
        }
        return !__builtin_add_overflow(elapsedNs, ns, &containerNs);
    }
};

// One demuxer chapter in nanoseconds of the elapsed movie timeline (loadChapters
// output). endNs 0 means the container stores no end for this chapter (FFmpeg's
// AV_NOPTS_VALUE).
struct Chapter {
    int64_t startNs = 0;
    int64_t endNs = 0;
    std::string name;
    bool operator==(const Chapter&) const = default;
};

struct FontAttachment {
    std::string name;
    std::string data;
};

// A container-timeline step reported as a discontinuity. A video/audio stream's
// decode timestamps only move forward by about one packet at a time, so a step
// backwards, or one much larger than the packet it follows, is evidence that the
// container's timeline jumped (a splice, a re-mux with a different origin, or
// FFmpeg's own wraparound handling turning a backwards step into a jump of
// hours). The jump is published and the elapsed timeline carries it: nothing is
// rebased for it, because a rewritten timeline would publish a position the
// movie does not have. A seek re-establishes the read position, so the step
// across it is not one, and sparse streams (subtitles) are not tracked at all:
// they are events, not a cadence.
constexpr int64_t kTimelineStepSlackNs = 1000 * 1000 * 1000;
struct TimelineStep {
    bool discontinuity = false;
    int64_t jumpNs = 0; // signed container step from the previous timestamp
    bool operator==(const TimelineStep&) const = default;
};
inline TimelineStep containerTimelineStep(bool havePrevious, int64_t previousDtsNs,
                                          int64_t previousDurationNs, int64_t dtsNs) {
    if (!havePrevious) return {};
    const int64_t step = dtsNs - previousDtsNs;
    return {step < 0 || step > previousDurationNs + kTimelineStepSlackNs, step};
}

// Whether an elapsed timestamp can be a position in a movie of `durationNs`
// (0 = unknown, which bounds nothing). `slackNs` absorbs a last frame that lands
// just past the declared end. A presentation outside that range is a different
// timeline, so the adapter boundary refuses it instead of publishing a position
// the movie does not have.
inline bool elapsedInFileRange(int64_t elapsedNs, int64_t durationNs, int64_t slackNs) {
    if (durationNs <= 0) return true;
    return elapsedNs >= -slackNs && elapsedNs <= durationNs + slackNs;
}

// Chapter as read from AVFormatContext (rational time base + title).
struct RawChapter {
    int timeBaseNum = 1;
    int timeBaseDen = 1;
    int64_t start = 0;
    int64_t end = 0;
    std::string title;
};

// One observed container-timeline discontinuity (Demuxer::timelineJumps).
struct TimelineJump {
    int streamIndex = -1;
    int64_t containerNs = 0; // where the container timeline stepped to
    int64_t jumpNs = 0;      // signed step from the previous timestamp on that stream
    bool operator==(const TimelineJump&) const = default;
};

// Sorts by start and synthesizes a leading empty 0-start chapter when
// the first chapter does not start at 0 (player expects chapter 0 at
// 00:00:00). Adapted from Kodi CDVDDemuxUtils::LoadChapters
// (GPL-2.0-or-later, xbmc/cores/VideoPlayer/DVDDemuxers/DVDDemuxUtils.cpp
// @ eb23114; see docs/kodi-reference.md).
// Timestamps are converted with FFmpeg's checked rescale, then placed on the
// elapsed movie timeline of `origin` — the same timeline the position uses, so a
// shifted source's chapters are not 300 s away from where it plays. A chapter
// whose start/end cannot be represented — before the timeline starts,
// overflowing int64 nanoseconds, or with an invalid time base — is refused
// (left out of the result) and reported in `refused` when that is given,
// rather than published at a wrong time.
std::vector<Chapter> loadChapters(std::vector<RawChapter> input,
                                  std::vector<RawChapter>* refused = nullptr,
                                  TimeOrigin origin = {});

// Effective frame rate for esInfo videoFpsValue/videoFpsScale: prefer
// avg_frame_rate; when it is 0/0 (common for VP9/AV1 in MKV) fall back
// to r_frame_rate. Returns {0,0} when neither is valid. Kodi sets these
// from the stream hint fpsrate/fpsscale (VideoPlayer @ eb23114).
struct FpsRateScale { int rate = 0; int scale = 0; bool operator==(const FpsRateScale&) const = default; };
FpsRateScale pickFpsRateScale(int avgNum, int avgDen, int rNum, int rDen);

// True for Dolby Vision codec tags dvhe/dvh1 (Kodi MediaPipelineWebOS
// SetupBitstreamConverter @ eb23114; files without either tag but with
// DV side data fall back to hvc1->dvh1 / else dvhe there — not done here:
// FFmpeg 8.1.2 headers expose no Dolby RPU frame side-data enum).
bool hasDolbyVisionTag(const std::string& codecTag);

// Exact decode-order comparison for the video dedupe cursor. File position
// is exact, dts is exact; pts is reordered by B-frames and is never compared.
enum class DecodeOrder { Before, After, Unknown };
inline DecodeOrder compareDecodeOrder(int64_t pktPos, bool pktHasDts, int64_t pktDtsNs,
                                      int64_t cursorPos, bool cursorHasDts, int64_t cursorDtsNs) {
    if (pktPos >= 0 && cursorPos >= 0)
        return pktPos <= cursorPos ? DecodeOrder::Before : DecodeOrder::After;
    if (pktHasDts && cursorHasDts)
        return pktDtsNs <= cursorDtsNs ? DecodeOrder::Before : DecodeOrder::After;
    return DecodeOrder::Unknown;
}

// Arming decision for the video dedupe cursor. No cursor (nothing was
// returned on this track) means there is nothing to deduplicate. A cursor
// with neither exact key cannot order any re-read packet: arming would
// silently disable dedupe and return possible duplicates, so it is rejected
// as ambiguous when ARMING instead of on the first packet.
struct DedupeArm {
    bool active = false;
    bool ambiguous = false;
};
inline DedupeArm dedupeArmDecision(bool haveCursor, int64_t cursorPos, bool cursorHasDts) {
    if (!haveCursor) return {};
    const bool orderable = cursorPos >= 0 || cursorHasDts;
    return DedupeArm{orderable, !orderable};
}

// Polled inside the open/probe/read/seek loops of one attempt. Returning true
// abandons it (DemuxError::Cancelled) instead of waiting for a stalled source:
// FFmpeg's interrupt callback for an open/probe, our own checks for later
// reads and seeks. The predicate is owned by the caller and must stay valid
// for the whole attempt.
using CancelCheck = std::function<bool()>;

// Why the last open/read/seek failed, so a caller can choose a recovery action
// instead of parsing message text.
enum class DemuxError {
    None,
    Open,        // avformat_open_input / range-avio open
    Probe,       // avformat_find_stream_info
    ProbeRewind, // probe read packets but the source cannot rewind to the start
    Read,        // av_read_frame
    Seek,        // av_seek_frame
    Cancelled,   // CancelCheck reported cancellation
};

// Local-file FFmpeg demuxer (M1 spike path). Owns I/O + timestamps;
// packets are copied into immutable Packet payloads. Compiled only
// when FFmpeg is found (SILO_HAVE_FFMPEG); the Impl hides FFmpeg types.
class Demuxer {
public:
    Demuxer();
    ~Demuxer();
    Demuxer(const Demuxer&) = delete;
    Demuxer& operator=(const Demuxer&) = delete;

    bool open(const std::string& path, std::string& error, CancelCheck cancel = {},
              std::stop_source stop = {});
    // libcurl range AVIO; SILO_HAVE_LIBCURL-guarded impl. `stop` is the
    // attempt's externally triggerable stop source: the caller keeps a copy
    // (std::stop_source copies share one state) and can request it from any
    // thread, which aborts an in-flight range transfer directly through curl
    // even before FFmpeg's interrupt callback exists. The predicate is the
    // second path and also requests the same source.
    bool openUrl(const std::string& url, std::string& error, CancelCheck cancel = {},
                 std::stop_source stop = {},
                 RangeAvio::RangePolicy policy = RangeAvio::RangePolicy::Standard,
                 const RangeAvio::GrantExpectations* grant = nullptr,
                 const RangeAvio::TransportConfig* transport = nullptr);
    // True only when openUrl() used a grant-bound Strict reader and the first
    // real range validated every pinned expectation.
    bool grantVerified() const { return grantVerified_; }
    std::string grantFailureReason() const;
    void close();
    bool isOpen() const;
    // The exact path/URL handed to FFmpeg by open()/openUrl(). Kept for
    // diagnostics; artifact identity uses sourceSha256(), which hashes the
    // descriptor FFmpeg actually opened instead of re-opening this name.
    const std::string& source() const { return source_; }
    // Stable identity of the bytes FFmpeg opened (RangeAvio::resourceIdentity).
    // Empty when the source cannot prove one, and for a local path, which has
    // no HTTP identity to compare.
    const std::string& resourceIdentity() const { return resourceIdentity_; }
    // What that evidence is worth: Verified for a strong validator, Uncertain
    // when only the locator and total length were observed, Unknown for a local
    // path or nothing observed.
    media::IdentityStrength identityStrength() const { return identityStrength_; }
    // The weak identity of the same locator and length (RangeAvio's own weak
    // accessor): the bytes could still differ. Empty unless identityStrength()
    // is Uncertain.
    const std::string& uncertainIdentity() const { return uncertainIdentity_; }
    // Transport evidence of an HTTP attempt (RangeAvio::Stats); nullopt for a
    // local path or a build without libcurl. Safe to poll from another thread:
    // RangeAvio publishes under its own lock.
    std::optional<RangeAvio::Stats> ioStats() const;
    // SHA-256 of the bytes behind the open AVIOContext (the same descriptor
    // FFmpeg reads), then rewinds to the pre-hash position. Empty when the
    // demuxer is closed, the context is not seekable, or the read/restore
    // failed.
    std::string sourceSha256();

    const std::vector<StreamInfo>& streams() const { return streams_; }
    const std::vector<Chapter>& chapters() const { return chapters_; }
    const std::vector<FontAttachment>& fontAttachments() const { return fontAttachments_; }
    const StreamInfo* findStream(StreamKind kind) const;
    int64_t durationNs() const { return durationNs_; }
    // The attempt's own time origin, established once when the attempt opened
    // (from the container, before the first read, so a seek needs no packet).
    // seekToNs() converts an elapsed target back through it.
    const TimeOrigin& timeOrigin() const { return timeOrigin_; }
    // Container-timeline discontinuities observed while reading, and the last
    // one. Evidence only: the elapsed timeline is never rewritten for them.
    uint64_t timelineJumps() const { return timelineJumps_; }
    const TimelineJump& lastTimelineJump() const { return lastTimelineJump_; }

    // Reads the next packet (any stream). Returns false at EOF or on
    // error; eof() distinguishes clean end from failure.
    bool readNext(Packet& out);
    bool eof() const { return eof_; }
    const std::string& error() const { return error_; }
    DemuxError errorClass() const { return errorClass_; }

    // Restrict returned audio packets to one stream (-1 = all audio).
    void selectAudioStream(int streamIndex) { selectedAudio_ = streamIndex; }

    // Seek to the nearest keyframe at/before targetNs, given in ELAPSED movie
    // nanoseconds: the container timestamp is recovered exactly through the
    // attempt's origin and converted with FFmpeg's checked rescale, so a
    // shifted source is not seeked to 300 s before where it plays. Returns
    // false on failure, including a target that cannot be represented.
    bool seekToNs(int64_t targetNs);

    // A backward seek re-reads video from a keyframe, so packets at or before
    // the last one returned were already handed out. Arming for one video
    // track makes readNext drop that track's already-returned packets (exact
    // decode order: file position, then dts) until the first new one, then
    // disarms itself. Other tracks and streams are untouched. Used by the
    // audio switch, which keeps the queued video instead of clearing it.
    // A packet whose decode order cannot be proven (no position and no dts on
    // one side) is dropped too, never returned as possibly-duplicate video;
    // dedupeAmbiguous() reports that so the caller can reject the reprime.
    void armVideoDedupe(int videoStreamIndex);
    bool dedupeAmbiguous() const { return dedupeAmbiguous_; }

private:
    bool finishOpen(std::string& error);
    struct Impl;
    std::unique_ptr<Impl> impl_;
    // Clears the per-open state and installs the attempt's cancellation.
    void beginOpen(CancelCheck cancel, std::stop_source stop);
    // Records a classified open failure (closes the attempt) and returns false.
    bool failOpen(DemuxError cls, const std::string& message, std::string& error);
    bool cancelled() const;
    // Classifies a failed range read: cancellation and a recorded transfer
    // failure are not a clean end of input. Returns true when the source
    // itself explains the failure (fcancel/fdetail filled in).
    bool sourceFailure(bool& fcancel, std::string& fdetail) const;
    std::vector<StreamInfo> streams_;
    std::vector<Chapter> chapters_;
    std::vector<FontAttachment> fontAttachments_;
    int selectedAudio_ = -1;
    int64_t durationNs_ = 0;
    TimeOrigin timeOrigin_;
    uint64_t timelineJumps_ = 0;
    TimelineJump lastTimelineJump_;
    // The container read position of the last returned video/audio packet of a
    // stream: its DTS and how much media that packet itself covers. Cleared by
    // every seek.
    struct StreamTimeline {
        int64_t dtsNs = 0;
        int64_t durationNs = 0;
    };
    std::map<int, StreamTimeline> timeline_;
    bool eof_ = false;
    std::string error_;
    DemuxError errorClass_ = DemuxError::None;
    CancelCheck cancel_;
    std::string source_; // exact path/URL passed to avformat_open_input
    std::string resourceIdentity_;
    std::string uncertainIdentity_;
    media::IdentityStrength identityStrength_ = media::IdentityStrength::Unknown;
    bool grantVerified_ = false;
    std::string grantFailure_;
    // Decode-order read cursor of the last returned packet, per video track
    // (a cursor from another track says nothing about the re-read one).
    struct VideoCursor {
        int64_t pos = -1;
        int64_t dtsNs = 0;
        bool hasDts = false;
    };
    std::map<int, VideoCursor> videoCursors_;
    // Baseline captured by armVideoDedupe() for one selected track.
    int dedupeStream_ = -1;
    bool dedupeVideo_ = false;
    int64_t dedupePos_ = -1;
    int64_t dedupeDtsNs_ = 0;
    bool dedupeHasDts_ = false;
    bool dedupeAmbiguous_ = false;
};

} // namespace player
