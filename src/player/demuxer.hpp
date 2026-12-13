#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <stop_token>
#include <string>
#include <vector>

#include "player/packet_queue.hpp"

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

// One demuxer chapter in nanoseconds (loadChapters output). endNs 0 means the
// container stores no end for this chapter (FFmpeg's AV_NOPTS_VALUE).
struct Chapter {
    int64_t startNs = 0;
    int64_t endNs = 0;
    std::string name;
    bool operator==(const Chapter&) const = default;
};

// Chapter as read from AVFormatContext (rational time base + title).
struct RawChapter {
    int timeBaseNum = 1;
    int timeBaseDen = 1;
    int64_t start = 0;
    int64_t end = 0;
    std::string title;
};

// Sorts by start and synthesizes a leading empty 0-start chapter when
// the first chapter does not start at 0 (player expects chapter 0 at
// 00:00:00). Adapted from Kodi CDVDDemuxUtils::LoadChapters
// (GPL-2.0-or-later, xbmc/cores/VideoPlayer/DVDDemuxers/DVDDemuxUtils.cpp
// @ eb23114; see docs/kodi-reference.md).
// Timestamps are converted with FFmpeg's checked rescale, so a long chapter
// comes out exact. A chapter whose start/end cannot be represented — negative,
// overflowing int64 nanoseconds, or with an invalid time base — is refused
// (left out of the result) and reported in `refused` when that is given,
// rather than published at a wrong time.
std::vector<Chapter> loadChapters(std::vector<RawChapter> input,
                                  std::vector<RawChapter>* refused = nullptr);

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
                 std::stop_source stop = {});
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
    // SHA-256 of the bytes behind the open AVIOContext (the same descriptor
    // FFmpeg reads), then rewinds to the pre-hash position. Empty when the
    // demuxer is closed, the context is not seekable, or the read/restore
    // failed.
    std::string sourceSha256();

    const std::vector<StreamInfo>& streams() const { return streams_; }
    const std::vector<Chapter>& chapters() const { return chapters_; }
    const StreamInfo* findStream(StreamKind kind) const;
    int64_t durationNs() const { return durationNs_; }

    // Reads the next packet (any stream). Returns false at EOF or on
    // error; eof() distinguishes clean end from failure.
    bool readNext(Packet& out);
    bool eof() const { return eof_; }
    const std::string& error() const { return error_; }
    DemuxError errorClass() const { return errorClass_; }

    // Restrict returned audio packets to one stream (-1 = all audio).
    void selectAudioStream(int streamIndex) { selectedAudio_ = streamIndex; }

    // Seek to the nearest keyframe at/before targetNs (video stream
    // time base via AVSEEK_FLAG_BACKWARD). Returns false on failure.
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
    int selectedAudio_ = -1;
    int64_t durationNs_ = 0;
    bool eof_ = false;
    std::string error_;
    DemuxError errorClass_ = DemuxError::None;
    CancelCheck cancel_;
    std::string source_; // exact path/URL passed to avformat_open_input
    std::string resourceIdentity_;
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
