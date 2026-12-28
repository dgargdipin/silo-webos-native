#include "player/demuxer.hpp"
#include "player/artifact_hash.hpp"
#include "player/range_avio.hpp"

#ifdef SILO_HAVE_FFMPEG

#define __STDC_CONSTANT_MACROS
extern "C" {
#include <libavcodec/avcodec.h>
#include <cstring>

#include <libavformat/avformat.h>
#include <libavutil/dovi_meta.h>

#include <libavutil/display.h>
#include <libavutil/mastering_display_metadata.h>
#include <libavutil/mem.h>
}

#include <algorithm>
#include <array>
#include <cmath>
#include <stop_token>
#include <utility>

namespace player {
namespace {

// Inspect the same length-prefixed HEVC samples the colour probe already
// reads. A remux can drop dvcC/dvvC while leaving Dolby Vision RPU NALs.
// Without a profile record we cannot infer a safe mode from the RPU alone.
bool hasUnconfiguredRpu(const StreamInfo& info, const AVPacket& packet) {
    if (info.hasDovi || info.codecName != "hevc" || info.extradata.size() < 23 ||
        info.extradata[0] != 1 || packet.size <= 0 || !packet.data) return false;
    const unsigned prefix = 1u + (info.extradata[21] & 3u);
    const auto size = static_cast<size_t>(packet.size);
    for (size_t pos = 0; size - pos >= prefix;) {
        uint32_t length = 0;
        for (unsigned i = 0; i < prefix; ++i) length = (length << 8) | packet.data[pos++];
        if (length < 2 || length > size - pos) return false;
        if (length > 2 && packet.data[pos] == 0x7c && packet.data[pos + 1] == 1 &&
            packet.data[pos + 2] == 0x19) return true;
        pos += length;
    }
    return false;
}

int64_t rescaleToNs(int64_t value, AVRational timeBase) {
    if (value == AV_NOPTS_VALUE) return 0;
    const AVRational kNs{1, 1000000000};
    return av_rescale_q(value, timeBase, kNs);
}

// Bridge from the caller's cancellation predicate into FFmpeg's interrupt
// callback. The callback runs inside a read attempt, so it can only stop the
// attempt at the next transfer boundary. The stop source is the attempt's
// externally triggerable cancellation: the caller owns a copy, so a request
// from another thread reaches curl directly even before this callback is
// installed, and the predicate requests the same source for FFmpeg.
struct CancelProbe {
    const CancelCheck* cancel = nullptr;
    std::stop_source* stop = nullptr;
};

int cancelInterrupt(void* opaque) {
    auto* probe = static_cast<CancelProbe*>(opaque);
    if (probe->stop && probe->stop->stop_requested()) return 1;
    if (probe->cancel && *probe->cancel && (*probe->cancel)()) {
        if (probe->stop) probe->stop->request_stop();
        return 1;
    }
    return 0;
}

// Container timestamp -> absolute nanoseconds. av_rescale_q multiplies 64-bit
// values safely and returns INT64_MIN when the result does not fit, so a value
// that cannot be placed is refused instead of landing at a wrong time: the plain
// `value * num * 1e9 / den` product overflows int64 for ordinary files (a 60 s
// Matroska chapter with its 1/1000000000 time base already does). A negative
// timestamp is legal here (a container may start before zero); AV_NOPTS_VALUE
// is not a position and is refused.
bool containerTimeNs(int64_t value, AVRational timeBase, int64_t& ns) {
    if (value == AV_NOPTS_VALUE || timeBase.num <= 0 || timeBase.den <= 0) return false;
    ns = av_rescale_q(value, timeBase, AVRational{1, 1000000000});
    return ns != AV_NOPTS_VALUE;
}

// A chapter's container timestamp on the elapsed movie timeline. A chapter that
// would land before the timeline starts has no position in the movie, so it is
// refused: clamping it to 0 would publish it at the wrong time.
bool chapterTimeNs(int64_t value, AVRational timeBase, const TimeOrigin& origin, int64_t& ns) {
    int64_t containerNs = 0;
    if (!containerTimeNs(value, timeBase, containerNs)) return false;
    return origin.toElapsed(containerNs, ns) && ns >= 0;
}

} // namespace

struct Demuxer::Impl {
    AVFormatContext* fmt = nullptr;
    std::unique_ptr<RangeAvio> avio; // owns AVIOContext while fmt->pb points at it
    CancelProbe probe;               // referenced by fmt->interrupt_callback
    // The attempt's cancellation, shared with curl and FFmpeg. A caller copy
    // can have already requested it before open() is even reached.
    std::stop_source stop;
};

Demuxer::Demuxer() : impl_(std::make_unique<Impl>()) {}
Demuxer::~Demuxer() { close(); }

bool Demuxer::isOpen() const { return impl_ && impl_->fmt != nullptr; }

const StreamInfo* Demuxer::findStream(StreamKind kind) const {
    for (const auto& s : streams_)
        if (s.kind == kind) return &s;
    return nullptr;
}

void Demuxer::close() {
    if (impl_ && impl_->fmt) {
        if (impl_->avio) impl_->fmt->pb = nullptr; // we free AVIOContext via RangeAvio below
        avformat_close_input(&impl_->fmt);
    }
    if (impl_) {
        impl_->avio.reset();
        impl_->probe.cancel = nullptr;
        impl_->probe.stop = nullptr;
        impl_->stop = std::stop_source{};
    }
    streams_.clear();
    chapters_.clear();
    fontAttachments_.clear();
    durationNs_ = 0;
    timeOrigin_ = {};
    timelineJumps_ = 0;
    lastTimelineJump_ = {};
    timeline_.clear();
    eof_ = false;
    source_.clear();
    resourceIdentity_.clear();
    uncertainIdentity_.clear();
    identityStrength_ = media::IdentityStrength::Unknown;
    videoCursors_.clear();
    dedupeVideo_ = false;
    dedupeStream_ = -1;
    dedupeAmbiguous_ = false;
    // Selection is per-open state: a reused demuxer must not inherit the
    // previous file's audio track.
    selectedAudio_ = -1;
    cancel_ = {};
}

void Demuxer::beginOpen(CancelCheck cancel, std::stop_source stop) {
    close();
    error_.clear();
    errorClass_ = DemuxError::None;
    cancel_ = std::move(cancel);
    impl_->stop = std::move(stop);
    impl_->probe.cancel = &cancel_;
    impl_->probe.stop = &impl_->stop;
}

bool Demuxer::cancelled() const {
    return (cancel_ && cancel_()) || impl_->stop.stop_requested();
}

bool Demuxer::sourceFailure(bool& fcancel, std::string& fdetail) const {
    if (!impl_->avio) return false;
    fcancel = impl_->avio->cancelled();
    fdetail = impl_->avio->lastError();
    return fcancel || !fdetail.empty();
}

bool Demuxer::failOpen(DemuxError cls, const std::string& message, std::string& error) {
    error = message;
    close();
    error_ = message;
    errorClass_ = cls;
    return false;
}

// Adapted from Kodi CDVDDemuxUtils::LoadChapters (GPL-2.0-or-later,
// DVDDemuxUtils.cpp @ eb23114): convert via time_base, sort by start,
// synthesize a leading empty chapter at 0 when the first starts later.
std::vector<Chapter> loadChapters(std::vector<RawChapter> input,
                                  std::vector<RawChapter>* refused, TimeOrigin origin) {
    std::vector<Chapter> result;
    result.reserve(input.size());
    for (const auto& c : input) {
        const AVRational timeBase{c.timeBaseNum, c.timeBaseDen};
        Chapter out;
        // An absent end is not a bad timestamp: FFmpeg stores AV_NOPTS_VALUE
        // for chapters whose end the container does not record, which keeps
        // endNs 0 ("no end known").
        int64_t endNs = 0;
        if (!chapterTimeNs(c.start, timeBase, origin, out.startNs) ||
            (c.end != AV_NOPTS_VALUE && !chapterTimeNs(c.end, timeBase, origin, endNs))) {
            if (refused) refused->push_back(c);
            continue;
        }
        out.endNs = endNs;
        out.name = c.title;
        result.push_back(std::move(out));
    }
    std::sort(result.begin(), result.end(),
              [](const Chapter& a, const Chapter& b) { return a.startNs < b.startNs; });
    if (!result.empty() && result.front().startNs != 0)
        result.insert(result.begin(), Chapter{0, 0, ""});
    return result;
}

FpsRateScale pickFpsRateScale(int avgNum, int avgDen, int rNum, int rDen) {
    if (avgNum > 0 && avgDen > 0) return {avgNum, avgDen};
    if (rNum > 0 && rDen > 0) return {rNum, rDen};
    return {};
}

DoviConfig parseDoviConfig(const uint8_t* data, size_t size) {
    DoviConfig out;
    if (!data || size < sizeof(AVDOVIDecoderConfigurationRecord)) return out;
    AVDOVIDecoderConfigurationRecord rec{};
    std::memcpy(&rec, data, sizeof(rec));
    out.profile = rec.dv_profile;
    out.level = rec.dv_level;
    out.rpuPresent = rec.rpu_present_flag != 0;
    out.elPresent = rec.el_present_flag != 0;
    out.blPresent = rec.bl_present_flag != 0;
    out.blSignalCompatibilityId = rec.dv_bl_signal_compatibility_id;
    return out;
}

DoviRoute classifyDovi(const DoviConfig& dv, const std::string& codecName, int videoTracks) {
    if (!dv.rpuPresent || !dv.blPresent) return DoviRoute::None;
    const bool hevc = codecName == "hevc";
    const bool av1 = codecName == "av1";
    switch (dv.profile) {
        case 5: // single-layer DV-only HEVC
            if (!hevc || dv.elPresent || dv.blSignalCompatibilityId != 0) return DoviRoute::None;
            return DoviRoute::DvOnly;
        case 7: // dual-layer BL+EL+RPU HEVC
            if (!hevc) return DoviRoute::None;
            // Dual-layer claim requires the EL and the UHD-BD compatibility id;
            // a separate EL track is not fed by us (ambiguous).
            if (!dv.elPresent || dv.blSignalCompatibilityId != 6) return DoviRoute::None;
            if (videoTracks > 1) return DoviRoute::None;
            return DoviRoute::Native;
        case 8: // single-layer with HDR10 (1) or HLG (4) base
            if (!hevc || dv.elPresent) return DoviRoute::None;
            if (dv.blSignalCompatibilityId != 1 && dv.blSignalCompatibilityId != 4)
                return DoviRoute::None;
            return DoviRoute::Native;
        case 10: // DV in AV1
            if (!av1 || dv.elPresent) return DoviRoute::None;
            if (dv.blSignalCompatibilityId == 0) return DoviRoute::DvOnly;
            if (dv.blSignalCompatibilityId == 1 || dv.blSignalCompatibilityId == 4)
                return DoviRoute::Native;
            return DoviRoute::None;
        default:
            return DoviRoute::None;
    }
}

bool hasDolbyVisionTag(const std::string& codecTag) {
    return codecTag == "dvhe" || codecTag == "dvh1";
}

namespace {
// FFmpeg's protocol lookup is case-sensitive even though URI schemes are not
// (RFC 3986 3.1): a pasted "HTTP://host/x" opened as "Protocol not found" while
// the identical lower-case link played. The scheme is normalised here, at the
// last boundary before a URI reaches the transport, so every caller benefits.
std::string normalizeScheme(const std::string& uri) {
    const auto end = uri.find("://");
    if (end == std::string::npos) return uri;
    std::string out = uri.substr(0, end);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    out.append(uri.substr(end));
    return out;
}
} // namespace

bool Demuxer::open(const std::string& path, std::string& error, CancelCheck cancel,
                   std::stop_source stop) {
    const std::string normalized = normalizeScheme(path);
    beginOpen(std::move(cancel), std::move(stop));
    source_ = normalized;
    // The context is allocated here so the attempt is interruptible before the
    // first read: avformat_open_input only honours a callback set on the
    // context it is handed.
    AVFormatContext* fmt = avformat_alloc_context();
    if (!fmt) return failOpen(DemuxError::Open, "avformat_alloc_context failed", error);
    fmt->interrupt_callback.callback = cancelInterrupt;
    fmt->interrupt_callback.opaque = &impl_->probe;
    int rc = avformat_open_input(&fmt, normalized.c_str(), nullptr, nullptr);
    if (rc < 0 || !fmt) {
        char buf[256];
        av_strerror(rc, buf, sizeof(buf));
        return failOpen(cancelled() ? DemuxError::Cancelled : DemuxError::Open,
                        "avformat_open_input failed: " + std::string(buf), error);
    }
    impl_->fmt = fmt;
    return finishOpen(error);
}

bool Demuxer::openUrl(const std::string& url, std::string& error, CancelCheck cancel,
                      std::stop_source stop, RangeAvio::RangePolicy policy,
                      const RangeAvio::GrantExpectations* grant,
                      const RangeAvio::TransportConfig* transport) {
    const std::string normalized = normalizeScheme(url);
    beginOpen(std::move(cancel), std::move(stop));
    source_ = normalized;
    grantVerified_ = false;
    grantFailure_.clear();
#ifdef SILO_HAVE_LIBCURL
    impl_->avio = std::make_unique<RangeAvio>();
    impl_->avio->setStopToken(impl_->stop.get_token());
    if (cancel_) impl_->avio->setReadInterrupt(cancel_);
    if (transport != nullptr) impl_->avio->configureTransport(*transport);
    std::string aerr;
    if (!impl_->avio->open(normalized, aerr, policy, grant)) {
        grantFailure_ = impl_->avio->grantFailureReason();
        const bool wasCancelled = impl_->avio->cancelled();
        impl_->avio.reset();
        return failOpen(wasCancelled ? DemuxError::Cancelled : DemuxError::Open,
                        "avformat_open_input failed (range-avio): " + aerr, error);
    }
    AVFormatContext* fmt = avformat_alloc_context();
    if (!fmt) {
        impl_->avio.reset();
        return failOpen(DemuxError::Open, "avformat_alloc_context failed (range-avio)", error);
    }
    fmt->pb = impl_->avio->context();
    fmt->interrupt_callback.callback = cancelInterrupt;
    fmt->interrupt_callback.opaque = &impl_->probe;
    int rc = avformat_open_input(&fmt, normalized.c_str(), nullptr, nullptr);
    if (rc < 0 || !fmt) {
        char buf[256];
        av_strerror(rc, buf, sizeof(buf));
        const std::string detail = "avformat_open_input failed (HTTP " +
                                   std::to_string(impl_->avio->httpCode()) + "): " +
                                   std::string(buf) + " range-avio: " + impl_->avio->lastError();
        const bool wasCancelled = impl_->avio->cancelled() || cancelled();
        grantFailure_ = impl_->avio->grantFailureReason();
        if (fmt) { if (impl_->avio) fmt->pb = nullptr; avformat_free_context(fmt); }
        // FFmpeg may replace the buffer but the AVIOContext stays caller
        // owned: RangeAvio::close() frees the current buffer and context.
        impl_->avio.reset();
        return failOpen(wasCancelled ? DemuxError::Cancelled : DemuxError::Open, detail, error);
    }
    impl_->fmt = fmt;
    return finishOpen(error);
#else
    (void)policy;
    (void)grant;
    (void)transport;
    return failOpen(DemuxError::Open, "openUrl: libcurl not linked (SILO_HAVE_LIBCURL)", error);
#endif
}

bool Demuxer::finishOpen(std::string& error) {
    AVFormatContext* fmt = impl_->fmt;
    if (cancelled()) return failOpen(DemuxError::Cancelled, "open cancelled", error);
    int rc = avformat_find_stream_info(fmt, nullptr);
    if (rc < 0) {
        char buf[256];
        av_strerror(rc, buf, sizeof(buf));
        // A cancelled probe surfaces as an arbitrary read error; report the
        // attempt as cancelled instead of blaming the source.
        return failOpen(cancelled() ? DemuxError::Cancelled : DemuxError::Probe,
                        "avformat_find_stream_info failed: " + std::string(buf), error);
    }
    durationNs_ = fmt->duration != AV_NOPTS_VALUE
                      ? av_rescale_q(fmt->duration, AVRational{1, AV_TIME_BASE}, AVRational{1, 1000000000})
                      : 0;
    resourceIdentity_ = impl_->avio ? impl_->avio->resourceIdentity() : std::string();
    if (impl_->avio) {
        grantVerified_ = impl_->avio->grantVerified();
        grantFailure_ = impl_->avio->grantFailureReason();
    }
    // The weak evidence travels with its own strength word: a length-only
    // observation may support an uncertain resume offer, never a verified one.
    identityStrength_ = impl_->avio ? impl_->avio->identityStrength()
                                     : media::IdentityStrength::Unknown;
    uncertainIdentity_ = impl_->avio ? impl_->avio->uncertainIdentity() : std::string();
    // The attempt's own origin, established here once and never rewritten by a
    // packet: a seek needs it before the first read, and a later discontinuity
    // must not re-baseline the positions already published. The container's own
    // start_time covers the whole attempt, so A/V offsets survive; the earliest
    // stream start is the fallback for a format that declares none.
    {
        int64_t originNs = 0;
        bool known = fmt->start_time != AV_NOPTS_VALUE &&
                     containerTimeNs(fmt->start_time, AVRational{1, AV_TIME_BASE}, originNs);
        if (!known) {
            bool haveStream = false;
            for (unsigned i = 0; i < fmt->nb_streams; ++i) {
                const AVStream* st = fmt->streams[i];
                int64_t streamNs = 0;
                if (!containerTimeNs(st->start_time, st->time_base, streamNs)) continue;
                if (!haveStream || streamNs < originNs) originNs = streamNs;
                haveStream = true;
            }
            known = haveStream;
        }
        timeOrigin_ = TimeOrigin{known ? originNs : 0, known, known && originNs < 0};
    }
    streams_.clear();
    {
        std::vector<RawChapter> raw;
        raw.reserve(fmt->nb_chapters);
        for (unsigned i = 0; i < fmt->nb_chapters; ++i) {
            const AVChapter* c = fmt->chapters[i];
            if (!c) continue;
            RawChapter rc;
            rc.timeBaseNum = c->time_base.num;
            rc.timeBaseDen = c->time_base.den;
            rc.start = c->start;
            rc.end = c->end;
            if (const AVDictionaryEntry* t = av_dict_get(c->metadata, "title", nullptr, 0))
                rc.title = t->value;
            raw.push_back(std::move(rc));
        }
        chapters_ = loadChapters(std::move(raw), nullptr, timeOrigin_);
    }
    for (unsigned i = 0; i < fmt->nb_streams; ++i) {
        const AVStream* st = fmt->streams[i];
        const AVCodecParameters* par = st->codecpar;
        StreamInfo info;
        info.index = (int)i;
        switch (par->codec_type) {
            case AVMEDIA_TYPE_VIDEO:
                // Cover art is a picture stored in the container, not a second
                // timed video: the disposition is the container's own statement
                // and such a stream has no presentation timeline. Counting it
                // as Video made an ordinary MP4 with artwork refuse as
                // "multiple video tracks". It stays in the inventory at its
                // source index so audio/subtitle indexes still line up.
                info.attachedPic = (st->disposition & AV_DISPOSITION_ATTACHED_PIC) != 0;
                info.kind = info.attachedPic ? StreamKind::Unknown : StreamKind::Video;
                break;
            case AVMEDIA_TYPE_AUDIO: info.kind = StreamKind::Audio; break;
            case AVMEDIA_TYPE_SUBTITLE: info.kind = StreamKind::Subtitle; break;
            case AVMEDIA_TYPE_ATTACHMENT: {
                info.kind = StreamKind::Unknown;
                if (par->extradata && par->extradata_size > 0 &&
                    par->extradata_size <= 4 * 1024 * 1024 && fontAttachments_.size() < 16) {
                    std::string fname;
                    std::string mime;
                    if (const AVDictionaryEntry* e = av_dict_get(st->metadata, "filename", nullptr, 0))
                        fname = e->value;
                    if (const AVDictionaryEntry* e = av_dict_get(st->metadata, "mimetype", nullptr, 0))
                        mime = e->value;
                    auto lower = [](std::string s) {
                        for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                        return s;
                    };
                    const std::string lf = lower(fname);
                    const std::string lm = lower(mime);
                    const bool isFont =
                        lm.find("font") != std::string::npos ||
                        lm.find("truetype") != std::string::npos ||
                        lm.find("opentype") != std::string::npos ||
                        lf.ends_with(".ttf") || lf.ends_with(".otf") ||
                        lf.ends_with(".ttc") || lf.ends_with(".woff");
                    if (isFont) {
                        FontAttachment att;
                        att.name = fname.empty() ? ("attachment-" + std::to_string(i) + ".ttf") : fname;
                        att.data.assign(reinterpret_cast<const char*>(par->extradata),
                                        static_cast<size_t>(par->extradata_size));
                        fontAttachments_.push_back(std::move(att));
                    }
                }
                break;
            }
            default: info.kind = StreamKind::Unknown; break;
        }
        const char* name = avcodec_get_name(par->codec_id);
        info.codecName = name ? name : "";
        { const uint32_t t = par->codec_tag; // little-endian fourcc
          info.codecTag = {char(t & 0xFF), char((t >> 8) & 0xFF), char((t >> 16) & 0xFF), char((t >> 24) & 0xFF)}; }
        info.width = par->width;
        info.height = par->height;
        const FpsRateScale fps = pickFpsRateScale(st->avg_frame_rate.num, st->avg_frame_rate.den,
                                                  st->r_frame_rate.num, st->r_frame_rate.den);
        info.fpsRate = fps.rate;
        info.fpsScale = fps.scale;
        info.sampleRate = par->sample_rate;
        info.profile = par->profile;
        info.channels = par->ch_layout.nb_channels;
        info.durationNs = rescaleToNs(st->duration, st->time_base);
        if (const AVDictionaryEntry* t = av_dict_get(st->metadata, "language", nullptr, 0))
            info.language = t->value;
        if (const AVDictionaryEntry* t = av_dict_get(st->metadata, "title", nullptr, 0))
            info.title = t->value;
        const int disposition = st->disposition;
        info.defaultTrack = (disposition & AV_DISPOSITION_DEFAULT) != 0;
        info.forced = (disposition & AV_DISPOSITION_FORCED) != 0;
        info.commentary = (disposition & AV_DISPOSITION_COMMENT) != 0;
        info.hearingImpaired = (disposition & AV_DISPOSITION_HEARING_IMPAIRED) != 0;
        info.visualImpaired = (disposition & AV_DISPOSITION_VISUAL_IMPAIRED) != 0;
        info.role = classifyStreamRole(info.commentary, info.hearingImpaired,
                                       info.visualImpaired);
        info.colorPrimaries = par->color_primaries;
        info.colorTransfer = par->color_trc;
        info.colorSpace = par->color_space;
        info.colorRange = par->color_range;
        const AVMasteringDisplayMetadata* md = nullptr;
        const AVContentLightMetadata* cl = nullptr;
        for (int sd = 0; sd < par->nb_coded_side_data; ++sd) {
            const AVPacketSideData* d = &par->coded_side_data[sd];
            if (d->type == AV_PKT_DATA_MASTERING_DISPLAY_METADATA)
                md = (const AVMasteringDisplayMetadata*)d->data;
            else if (d->type == AV_PKT_DATA_CONTENT_LIGHT_LEVEL)
                cl = (const AVContentLightMetadata*)d->data;
        }
        if (md) {
            info.hasMasteringPrimaries = md->has_primaries != 0;
            info.hasMasteringLuminance = md->has_luminance != 0;
            if (md->has_primaries) {
                for (int c = 0; c < 3; ++c) {
                    info.primX[c] = (int)lround(av_q2d(md->display_primaries[c][0]) * 50000.0);
                    info.primY[c] = (int)lround(av_q2d(md->display_primaries[c][1]) * 50000.0);
                }
                info.whiteX = (int)lround(av_q2d(md->white_point[0]) * 50000.0);
                info.whiteY = (int)lround(av_q2d(md->white_point[1]) * 50000.0);
            }
            if (md->has_luminance) {
                info.minLuminanceX10000 = (int)lround(av_q2d(md->min_luminance) * 10000.0);
                info.maxLuminanceX10000 = (int)lround(av_q2d(md->max_luminance) * 10000.0);
            }
        }
        if (cl) {
            info.hasContentLight = true;
            info.maxCLL = (int)cl->MaxCLL;
            info.maxFALL = (int)cl->MaxFALL;
        }
        if (const AVPacketSideData* dv = av_packet_side_data_get(
                par->coded_side_data, par->nb_coded_side_data, AV_PKT_DATA_DOVI_CONF)) {
            info.dovi = parseDoviConfig(dv->data, dv->size);
            info.hasDovi = info.dovi.profile > 0;
            // Present but unparseable is a DV declaration without a usable
            // record, not an SDR stream: only an existing dvhe/dvh1 tag used
            // to catch that, so every other container lost it silently.
            info.doviRecordMalformed = !info.hasDovi;
        }
        if (par->extradata && par->extradata_size > 0)
            info.extradata.assign(par->extradata, par->extradata + par->extradata_size);
        streams_.push_back(std::move(info));
    }
    // Frame-based extraction: codecpar often carries no colour/mastering
    // data in FFmpeg 8; the first decoded frame's side data does.
    for (auto& info : streams_) {
        if (info.kind != StreamKind::Video) continue;
        const AVCodec* dec = avcodec_find_decoder_by_name(info.codecName.c_str());
        if (!dec) break;
        AVCodecContext* cctx = avcodec_alloc_context3(dec);
        if (!cctx) break;
        const AVCodecParameters* par = fmt->streams[info.index]->codecpar;
        if (avcodec_parameters_to_context(cctx, par) < 0) { avcodec_free_context(&cctx); break; }
        if (avcodec_open2(cctx, dec, nullptr) < 0) { avcodec_free_context(&cctx); break; }
        AVFrame* frame = av_frame_alloc();
        if (!frame) { avcodec_free_context(&cctx); break; }
        bool got = false;
        for (int i = 0; i < 60 && !got; ++i) {
            if (cancelled()) break;
            AVPacket* pk = av_packet_alloc();
            if (!pk) break;
            // av_read_frame into fmt indexed packet: use local packet copy via fmt read
            int rc = av_read_frame(fmt, pk);
            if (rc < 0) { av_packet_free(&pk); break; }
            if (pk->stream_index == info.index) {
                if (hasUnconfiguredRpu(info, *pk)) info.doviRecordMalformed = true;
                if (avcodec_send_packet(cctx, pk) == 0) {
                    if (avcodec_receive_frame(cctx, frame) == 0) got = true;
                }
            }
            av_packet_free(&pk);
        }
        if (got) {
            if (info.colorPrimaries == 2) info.colorPrimaries = frame->color_primaries;
            if (info.colorTransfer == 2) info.colorTransfer = frame->color_trc;
            if (info.colorSpace == 2) info.colorSpace = frame->colorspace;
            if (!info.hasMasteringPrimaries || !info.hasMasteringLuminance) {
                const AVFrameSideData* sd =
                    av_frame_get_side_data(frame, AV_FRAME_DATA_MASTERING_DISPLAY_METADATA);
                const AVMasteringDisplayMetadata* md =
                    (sd && sd->size >= sizeof(AVMasteringDisplayMetadata))
                        ? (const AVMasteringDisplayMetadata*)sd->data
                        : nullptr;
                if (md) {
                    if (md->has_primaries) {
                        info.hasMasteringPrimaries = true;
                        for (int c = 0; c < 3; ++c) {
                            info.primX[c] = (int)lround(av_q2d(md->display_primaries[c][0]) * 50000.0);
                            info.primY[c] = (int)lround(av_q2d(md->display_primaries[c][1]) * 50000.0);
                        }
                        info.whiteX = (int)lround(av_q2d(md->white_point[0]) * 50000.0);
                        info.whiteY = (int)lround(av_q2d(md->white_point[1]) * 50000.0);
                    }
                    if (md->has_luminance) {
                        info.hasMasteringLuminance = true;
                        info.minLuminanceX10000 = (int)lround(av_q2d(md->min_luminance) * 10000.0);
                        info.maxLuminanceX10000 = (int)lround(av_q2d(md->max_luminance) * 10000.0);
                    }
                }
            }
            if (!info.hasContentLight) {
                const AVFrameSideData* sd =
                    av_frame_get_side_data(frame, AV_FRAME_DATA_CONTENT_LIGHT_LEVEL);
                const AVContentLightMetadata* cl =
                    (sd && sd->size >= sizeof(AVContentLightMetadata))
                        ? (const AVContentLightMetadata*)sd->data
                        : nullptr;
                if (cl) {
                    info.hasContentLight = true;
                    info.maxCLL = (int)cl->MaxCLL;
                    info.maxFALL = (int)cl->MaxFALL;
                }
            }
        }
        if (frame) av_frame_free(&frame);
        avcodec_free_context(&cctx);
        if (cancelled())
            return failOpen(DemuxError::Cancelled, "open cancelled during metadata probe", error);
        // The probe consumed packets, so reads may only resume once it
        // accepts a seek back to the start (an index-based demuxer records
        // the target and moves on the next read). A rejected rewind would
        // silently start playback mid-file, so the open fails instead.
        const int seekRc = av_seek_frame(fmt, info.index, 0, AVSEEK_FLAG_BACKWARD);
        if (seekRc < 0) {
            char buf[256];
            av_strerror(seekRc, buf, sizeof(buf));
            return failOpen(DemuxError::ProbeRewind,
                            "metadata probe could not restore the read position: " + std::string(buf),
                            error);
        }
        break;
    }
    return true;
}

bool Demuxer::readNext(Packet& out) {
    if (!isOpen() || eof_) return false;
    while (true) {
    if (cancelled()) {
        error_ = "read cancelled";
        errorClass_ = DemuxError::Cancelled;
        return false;
    }
    AVPacket* pkt = av_packet_alloc();
    if (!pkt) {
        error_ = "av_packet_alloc failed";
        errorClass_ = DemuxError::Read;
        return false;
    }
    int rc = av_read_frame(impl_->fmt, pkt);
    if (rc < 0) {
        av_packet_free(&pkt);
        // Cancellation and a range transfer failure are not a clean end of
        // input: FFmpeg can surface either as AVERROR_EOF once the read
        // callback has failed, so the source is asked before EOF is believed.
        bool sourceCancelled = false;
        std::string sourceDetail;
        const bool sourceFailed = sourceFailure(sourceCancelled, sourceDetail);
        if (rc == AVERROR_EOF && cancelled()) sourceCancelled = true;
        if (sourceCancelled || rc == AVERROR_EXIT) {
            error_ = "read cancelled";
            errorClass_ = DemuxError::Cancelled;
            return false;
        }
        if (sourceFailed) {
            error_ = "av_read_frame failed: " + sourceDetail;
            errorClass_ = DemuxError::Read;
            return false;
        }
        if (rc == AVERROR_EOF) {
            eof_ = true;
            return false;
        }
        char buf[256];
        av_strerror(rc, buf, sizeof(buf));
        error_ = "av_read_frame failed: " + std::string(buf);
        errorClass_ = DemuxError::Read;
        return false;
    }
    const AVStream* st = impl_->fmt->streams[pkt->stream_index];
    if (selectedAudio_ >= 0 && st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO &&
        pkt->stream_index != selectedAudio_) {
        av_packet_free(&pkt);
        continue;
    }
    const int64_t pktPos = pkt->pos;
    Packet p;
    const StreamInfo* info = nullptr;
    for (const auto& s : streams_)
        if (s.index == pkt->stream_index) info = &s;
    p.kind = info ? info->kind : StreamKind::Unknown;
    p.streamIndex = pkt->stream_index;
    p.hasPts = pkt->pts != AV_NOPTS_VALUE;
    p.hasDts = pkt->dts != AV_NOPTS_VALUE;
    // Container timestamps are placed on the attempt's elapsed timeline here, at
    // the one boundary that owns them, with a checked conversion: a timestamp
    // that cannot be placed is refused instead of being truncated into a wrong
    // position (positions, checkpoints and cues all come from these values).
    int64_t ptsContainerNs = 0, dtsContainerNs = 0;
    const bool ptsPlaced = !p.hasPts || (containerTimeNs(pkt->pts, st->time_base, ptsContainerNs) &&
                                         timeOrigin_.toElapsed(ptsContainerNs, p.ptsNs));
    const bool dtsPlaced = !p.hasDts || (containerTimeNs(pkt->dts, st->time_base, dtsContainerNs) &&
                                         timeOrigin_.toElapsed(dtsContainerNs, p.dtsNs));
    if (!ptsPlaced || !dtsPlaced) {
        av_packet_free(&pkt);
        error_ = "packet timestamp does not fit the elapsed movie timeline";
        errorClass_ = DemuxError::Read;
        return false;
    }
    p.durationNs = pkt->duration > 0 ? rescaleToNs(pkt->duration, st->time_base) : 0;
    // A video/audio stream's timeline step is evidence: a backwards step, or one
    // much larger than the packet it follows, means the container's timeline
    // jumped. It is published, never absorbed: the elapsed timeline of the
    // segments already handed out is not rewritten under the caller.
    if (p.hasDts && (p.kind == StreamKind::Video || p.kind == StreamKind::Audio)) {
        const auto it = timeline_.find(p.streamIndex);
        const bool havePrevious = it != timeline_.end();
        const TimelineStep step =
            containerTimelineStep(havePrevious, havePrevious ? it->second.dtsNs : 0,
                                  havePrevious ? it->second.durationNs : 0, dtsContainerNs);
        if (step.discontinuity) {
            ++timelineJumps_;
            lastTimelineJump_ = TimelineJump{p.streamIndex, dtsContainerNs, step.jumpNs};
        }
        timeline_[p.streamIndex] = StreamTimeline{dtsContainerNs, p.durationNs};
    }
    p.keyFrame = (pkt->flags & AV_PKT_FLAG_KEY) != 0;
    if (p.kind == StreamKind::Video) {
        if (dedupeVideo_ && p.streamIndex == dedupeStream_) {
            // Exact decode order only. PTS is reordered by B-frames, so it can
            // neither prove a packet is old nor that it is new.
            switch (compareDecodeOrder(pktPos, p.hasDts, p.dtsNs, dedupePos_, dedupeHasDts_,
                                       dedupeDtsNs_)) {
                case DecodeOrder::Before:
                    av_packet_free(&pkt);
                    continue;
                case DecodeOrder::After:
                    dedupeVideo_ = false; // first packet past the old read position
                    break;
                case DecodeOrder::Unknown:
                    // No position and no dts on one side: this packet cannot
                    // be proven past the old read position, so returning it
                    // could duplicate video already queued. Reject the
                    // ambiguous reprime rather than guess from reordered PTS;
                    // the caller is told so it can fail the switch.
                    dedupeAmbiguous_ = true;
                    av_packet_free(&pkt);
                    continue;
            }
        }
        VideoCursor& cur = videoCursors_[p.streamIndex];
        cur.pos = pktPos;
        cur.dtsNs = p.hasDts ? p.dtsNs : 0;
        cur.hasDts = p.hasDts;
    }
    auto bytes = std::make_unique<std::string>();
    if (pkt->size > 0 && pkt->data) bytes->assign((const char*)pkt->data, (size_t)pkt->size);
    p.data = std::shared_ptr<const std::string>(std::move(bytes));
    av_packet_free(&pkt);
    out = std::move(p);
    return true;
    } // while(true): skip non-selected audio packets
}

void Demuxer::armVideoDedupe(int videoStreamIndex) {
    dedupeStream_ = videoStreamIndex;
    const auto it = videoCursors_.find(videoStreamIndex);
    const bool haveCursor = it != videoCursors_.end();
    dedupePos_ = haveCursor ? it->second.pos : -1;
    dedupeDtsNs_ = haveCursor ? it->second.dtsNs : 0;
    dedupeHasDts_ = haveCursor && it->second.hasDts;
    const DedupeArm arm = dedupeArmDecision(haveCursor, dedupePos_, dedupeHasDts_);
    dedupeVideo_ = arm.active;
    // No cursor: nothing was returned on this track, nothing to deduplicate.
    // A cursor with neither position nor dts cannot order a re-read packet:
    // reject the reprime now instead of silently returning duplicates.
    dedupeAmbiguous_ = arm.ambiguous;
}

std::string Demuxer::sourceSha256() {
    if (!isOpen() || !impl_->fmt->pb) return {};
    AVIOContext* pb = impl_->fmt->pb;
    const int64_t restore = avio_tell(pb);
    if (restore < 0 || avio_seek(pb, 0, SEEK_SET) < 0) return {};
    Sha256 hash;
    std::array<uint8_t, 64 * 1024> block;
    bool ok = true;
    while (true) {
        const int n = avio_read(pb, block.data(), block.size());
        if (n == AVERROR_EOF) break;
        if (n < 0) {
            ok = false;
            break;
        }
        if (n == 0) break;
        hash.update(block.data(), static_cast<size_t>(n));
    }
    // The hash read consumed the descriptor: put the demuxer back exactly
    // where it was, or the following packet reads would skip the prefix.
    if (avio_seek(pb, restore, SEEK_SET) < 0) {
        error_ = "source hash: could not restore demux position";
        return {};
    }
    if (!ok) {
        error_ = "source hash: read failed";
        return {};
    }
    return Sha256::hex(hash.finish());
}

bool Demuxer::seekToNs(int64_t targetNs) {
    if (!isOpen()) {
        error_ = "seek on closed demuxer";
        errorClass_ = DemuxError::Seek;
        return false;
    }
    if (cancelled()) {
        error_ = "seek cancelled";
        errorClass_ = DemuxError::Cancelled;
        return false;
    }
    const StreamInfo* video = findStream(StreamKind::Video);
    const int streamIndex = video ? video->index : -1;
    const AVStream* st = streamIndex >= 0 ? impl_->fmt->streams[streamIndex] : nullptr;
    int64_t ts = 0;
    if (st) {
        // Back through the attempt's origin, then FFmpeg's checked rescale: the
        // elapsed target the viewer/caller used lands on the container
        // timestamp this stream is indexed in, never a cast-shaped guess.
        int64_t containerNs = 0;
        if (!timeOrigin_.toContainer(targetNs, containerNs)) {
            error_ = "seek target does not fit the container timeline";
            errorClass_ = DemuxError::Seek;
            return false;
        }
        ts = av_rescale_q(containerNs, AVRational{1, 1000000000}, st->time_base);
        if (ts == AV_NOPTS_VALUE) {
            error_ = "seek target does not fit the stream time base";
            errorClass_ = DemuxError::Seek;
            return false;
        }
    }
    int rc = av_seek_frame(impl_->fmt, streamIndex, ts, AVSEEK_FLAG_BACKWARD);
    if (rc < 0) {
        char buf[256];
        av_strerror(rc, buf, sizeof(buf));
        bool sourceCancelled = false;
        std::string sourceDetail;
        const bool sourceFailed = sourceFailure(sourceCancelled, sourceDetail);
        error_ = "av_seek_frame failed: " + std::string(buf);
        if (sourceCancelled || cancelled()) {
            errorClass_ = DemuxError::Cancelled;
        } else {
            if (sourceFailed) error_ += " (range: " + sourceDetail + ")";
            errorClass_ = DemuxError::Seek;
        }
        return false;
    }
    eof_ = false;
    // The read position was re-established deliberately: the step across the
    // seek is not a container discontinuity, and the next packet of each stream
    // is the new baseline.
    timeline_.clear();
    errorClass_ = DemuxError::None;
    return true;
}

std::string Demuxer::grantFailureReason() const {
#ifdef SILO_HAVE_LIBCURL
    if (impl_ && impl_->avio) {
        const std::string live = impl_->avio->grantFailureReason();
        if (!live.empty()) return live;
    }
#endif
    return grantFailure_;
}

std::optional<RangeAvio::Stats> Demuxer::ioStats() const {
#ifdef SILO_HAVE_LIBCURL
    if (!impl_ || !impl_->avio) return std::nullopt;
    return impl_->avio->stats();
#else
    return std::nullopt;
#endif
}

} // namespace player

#endif // SILO_HAVE_FFMPEG
