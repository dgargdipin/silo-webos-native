#include "player/subtitle_decoder.hpp"
#include "player/demuxer.hpp"

namespace player {

bool SubtitleDecoder::isBitmapCodecName(const std::string& name) {
    return name == "pgssub" || name == "dvdsub" || name == "xsub" ||
           name == "dvbsub" || name == "dvd_subtitle" || name == "hdmv_pgs_subtitle" ||
           name == "vobsub";
}

} // namespace player

#ifdef SILO_HAVE_FFMPEG

#define __STDC_CONSTANT_MACROS
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/mem.h>
}

#include <algorithm>
#include <cstring>
#include <utility>

namespace player {
namespace {

// Converts a full "Dialogue: Layer,Start,End,Style,Name,ML,MR,MV,
// Effect,Text" line (ffmpeg subtitle_to_ass output for text-only
// decoders) to ass_process_chunk format with a synthesized
// ReadOrder. Non-Dialogue input (ass/ssa chunk format) passes through.
std::string toAssChunk(const std::string& ass, int readOrder, bool& converted) {
    converted = false;
    const char* prefix = "Dialogue:";
    const size_t plen = std::strlen(prefix);
    if (ass.compare(0, plen, prefix) != 0) return ass;
    std::string body = ass.substr(plen);
    if (!body.empty() && body[0] == ' ') body.erase(body.begin());
    // Skip Layer,Start,End; keep Style..Text (everything from field 4).
    size_t pos = 0;
    for (int f = 0; f < 3; ++f) {
        pos = body.find(',', pos);
        if (pos == std::string::npos) return ass; // malformed: pass through
        ++pos;
    }
    converted = true;
    const std::string layer = body.substr(0, body.find(','));
    return std::to_string(readOrder) + "," + layer + "," + body.substr(pos);
}

// FFmpeg bitmap rects are paletted: data[0] = indices, data[1] = native-endian
// ARGB words. Convert to straight RGBA pixels.
SubtitleBitmapRect convertBitmap(const AVSubtitleRect* rect, int64_t startMs, int64_t durationMs) {
    SubtitleBitmapRect out;
    out.x = rect->x;
    out.y = rect->y;
    out.w = rect->w;
    out.h = rect->h;
    out.startMs = startMs;
    out.durationMs = durationMs;
    if (rect->w <= 0 || rect->h <= 0 || !rect->data[0] || !rect->data[1]) return out;
    const int nb = std::clamp(rect->nb_colors, 1, 256);
    out.rgba.resize((size_t)rect->w * (size_t)rect->h * 4u);
    for (int y = 0; y < rect->h; ++y) {
        const uint8_t* row = rect->data[0] + (size_t)y * (size_t)rect->linesize[0];
        uint8_t* dst = out.rgba.data() + (size_t)y * (size_t)rect->w * 4u;
        for (int x = 0; x < rect->w; ++x) {
            const int idx = std::min((int)row[x], nb - 1);
            const uint8_t* pal = rect->data[1] + (size_t)idx * 4u;
            uint32_t argb = 0;
            std::memcpy(&argb,pal,sizeof(argb));
            dst[x*4] = argb >> 16;
            dst[x*4+1] = argb >> 8;
            dst[x*4+2] = argb;
            dst[x*4+3] = argb >> 24;
        }
    }
    return out;
}

} // namespace

struct SubtitleDecoder::Impl {
    AVCodecContext* ctx = nullptr;
    int nextReadOrder = 0;
};

SubtitleDecoder::SubtitleDecoder() : impl_(std::make_unique<Impl>()) {}
SubtitleDecoder::~SubtitleDecoder() { close(); }

bool SubtitleDecoder::isOpen() const { return impl_ && impl_->ctx != nullptr; }

void SubtitleDecoder::close() {
    if (impl_ && impl_->ctx) avcodec_free_context(&impl_->ctx);
    codecName_.clear();
    bitmapCodec_ = false;
    packetsDecoded_ = 0;
    packetsSkipped_ = 0;
}

bool SubtitleDecoder::supported(const StreamInfo& stream, std::string& detail) {
    const AVCodec* dec = avcodec_find_decoder_by_name(stream.codecName.c_str());
    if (!dec && (stream.codecName == "hdmv_pgs_subtitle" || stream.codecName == "pgssub"))
        dec = avcodec_find_decoder(AV_CODEC_ID_HDMV_PGS_SUBTITLE);
    if (!dec && (stream.codecName == "dvd_subtitle" || stream.codecName == "vobsub"))
        dec = avcodec_find_decoder(AV_CODEC_ID_DVD_SUBTITLE);
    if (!dec) {
        detail = "subtitle decoder not found: " + stream.codecName;
        return false;
    }
    if (dec->type != AVMEDIA_TYPE_SUBTITLE) {
        detail = "codec is not a subtitle decoder: " + stream.codecName;
        return false;
    }
    detail.clear();
    return true;
}

bool SubtitleDecoder::open(const StreamInfo& stream, std::string& error) {
    close();
    codecName_ = stream.codecName;
    bitmapCodec_ = SubtitleDecoder::isBitmapCodecName(stream.codecName);
    if (!supported(stream, error)) return false;
    const AVCodec* dec = avcodec_find_decoder_by_name(stream.codecName.c_str());
    if (!dec && (stream.codecName == "hdmv_pgs_subtitle" || stream.codecName == "pgssub"))
        dec = avcodec_find_decoder(AV_CODEC_ID_HDMV_PGS_SUBTITLE);
    if (!dec && (stream.codecName == "dvd_subtitle" || stream.codecName == "vobsub"))
        dec = avcodec_find_decoder(AV_CODEC_ID_DVD_SUBTITLE);
    AVCodecContext* ctx = avcodec_alloc_context3(dec);
    if (!ctx) {
        error = "avcodec_alloc_context3 failed";
        return false;
    }
    // Extradata (ASS codec-private in Matroska) via codec parameters.
    if (!stream.extradata.empty()) {
        AVCodecParameters* par = avcodec_parameters_alloc();
        if (par) {
            par->codec_type = AVMEDIA_TYPE_SUBTITLE;
            par->codec_id = dec->id;
            par->extradata = (uint8_t*)av_memdup(stream.extradata.data(), stream.extradata.size());
            par->extradata_size = (int)stream.extradata.size();
            avcodec_parameters_to_context(ctx, par);
            avcodec_parameters_free(&par);
        }
    }
    if (stream.width > 0) ctx->width = stream.width;
    if (stream.height > 0) ctx->height = stream.height;
    // Packet pts/duration are passed in ns (Demuxer rescaled them).
    ctx->time_base = AVRational{1, 1000000000};
    ctx->pkt_timebase = ctx->time_base;
    const int rc = avcodec_open2(ctx, dec, nullptr);
    if (rc < 0) {
        char buf[256];
        av_strerror(rc, buf, sizeof(buf));
        error = std::string("avcodec_open2 failed for ") + stream.codecName + ": " + buf;
        avcodec_free_context(&ctx);
        return false;
    }
    impl_->ctx = ctx;
    return true;
}

bool SubtitleDecoder::decode(const Packet& pkt, DecodedSubtitle& out) {
    out = DecodedSubtitle{};
    if (!isOpen()) return false;
    if (!pkt.data || pkt.data->empty()) {
        packetsSkipped_++;
        return true;
    }
    AVPacket* avpkt = av_packet_alloc();
    if (!avpkt) return false;
    // avpkt owns a padded copy: demuxer payloads carry no FFmpeg padding.
    if (av_new_packet(avpkt, (int)pkt.data->size()) < 0) {
        av_packet_free(&avpkt);
        return false;
    }
    std::memcpy(avpkt->data, pkt.data->data(), pkt.data->size());
    avpkt->pts = pkt.hasPts ? pkt.ptsNs : AV_NOPTS_VALUE;
    avpkt->dts = pkt.hasDts ? pkt.dtsNs : AV_NOPTS_VALUE;
    avpkt->duration = pkt.durationNs > 0 ? pkt.durationNs : AV_NOPTS_VALUE;
    avpkt->stream_index = pkt.streamIndex;

    AVSubtitle sub{};
    int got = 0;
    const int rc = avcodec_decode_subtitle2(impl_->ctx, &sub, &got, avpkt);
    av_packet_free(&avpkt);
    if (rc < 0) {
        packetsSkipped_++;
        return true; // undecodable packet (e.g. fragment): not fatal
    }
    packetsDecoded_++;
    if (!got) return true;

    // FFmpeg populates sub.pts in AV_TIME_BASE (microseconds) from the owning
    // display-set segment (crucial when PGS PCS and END arrive in separate
    // packets); fall back to packet PTS when AV_NOPTS_VALUE.
    const int64_t ptsMs = (sub.pts != AV_NOPTS_VALUE)
                              ? (sub.pts / 1000)
                              : (pkt.hasPts ? pkt.ptsNs / 1000000 : 0);
    const int64_t pktDurMs = pkt.durationNs > 0 ? pkt.durationNs / 1000000 : 0;
    const int64_t startMs = ptsMs + (int64_t)sub.start_display_time;
    const bool openEndedBitmap = bitmapCodec_ && (sub.end_display_time == UINT32_MAX);
    int64_t durationMs = 0;
    if (openEndedBitmap) {
        // PGS has no explicit end time in the showing display set; FFmpeg sets
        // end_display_time = UINT32_MAX and clears via the next display set.
        // Cap fallback duration to 30s in case a clear packet is lost, and mark
        // this display set as replacing prior open bitmap cues at startMs.
        durationMs = pktDurMs > 0 ? pktDurMs : 30000;
        out.replacesBitmap = true;
        out.clearMs = startMs;
    } else {
        durationMs = (int64_t)sub.end_display_time - (int64_t)sub.start_display_time;
        if (durationMs <= 0) durationMs = pktDurMs;
        if (bitmapCodec_ && durationMs <= 0) {
            durationMs = 30000;
            out.replacesBitmap = true;
            out.clearMs = startMs;
        }
    }

    if (bitmapCodec_ && sub.num_rects == 0) {
        out.clearsBitmap = true;
        out.clearMs = startMs;
    }

    for (unsigned r = 0; r < sub.num_rects; ++r) {
        const AVSubtitleRect* rect = sub.rects[r];
        if (!rect) continue;
        if (rect->type == SUBTITLE_BITMAP) {
            SubtitleBitmapRect bmp = convertBitmap(rect, startMs, durationMs);
            bmp.sourceWidth = impl_->ctx->width;
            bmp.sourceHeight = impl_->ctx->height;
            if (bmp.w > 0 && bmp.h > 0 && !bmp.rgba.empty())
                out.bitmaps.push_back(std::move(bmp));
        } else if (rect->ass && rect->ass[0]) {
            SubtitleTextChunk chunk;
            bool converted = false;
            chunk.ass = toAssChunk(rect->ass, impl_->nextReadOrder, converted);
            if (converted) impl_->nextReadOrder++;
            chunk.startMs = startMs;
            chunk.durationMs = durationMs;
            out.text.push_back(std::move(chunk));
        } else if (rect->text && rect->text[0]) {
            // Text-only rect without an ASS line: synthesize a minimal
            // ass_process_chunk event (ReadOrder,Layer,Style,...).
            SubtitleTextChunk chunk;
            chunk.ass = std::to_string(impl_->nextReadOrder++) +
                        ",0,Default,,0,0,0,," + rect->text;
            chunk.startMs = startMs;
            chunk.durationMs = durationMs;
            out.text.push_back(std::move(chunk));
        }
    }
    avsubtitle_free(&sub);
    return true;
}

} // namespace player

#else // !SILO_HAVE_FFMPEG

namespace player {
struct SubtitleDecoder::Impl {};
SubtitleDecoder::SubtitleDecoder() : impl_(std::make_unique<Impl>()) {}
SubtitleDecoder::~SubtitleDecoder() = default;
bool SubtitleDecoder::supported(const StreamInfo&, std::string& detail) {
    detail = "SubtitleDecoder requires SILO_HAVE_FFMPEG";
    return false;
}
bool SubtitleDecoder::isOpen() const { return false; }
void SubtitleDecoder::close() {}
bool SubtitleDecoder::open(const StreamInfo&, std::string& error) {
    error = "SubtitleDecoder requires SILO_HAVE_FFMPEG";
    return false;
}
bool SubtitleDecoder::decode(const Packet&, DecodedSubtitle&) { return false; }
} // namespace player

#endif // SILO_HAVE_FFMPEG
