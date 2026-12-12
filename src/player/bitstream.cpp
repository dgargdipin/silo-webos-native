#include "player/bitstream.hpp"

#ifdef SILO_HAVE_FFMPEG

#define __STDC_CONSTANT_MACROS
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavcodec/bsf.h>
#include <libavutil/mem.h>
}

#include <cstring>

namespace player {

struct AnnexBConverter::Impl {};

AnnexBConverter::AnnexBConverter() : impl_(std::make_unique<Impl>()) {}

AnnexBConverter::~AnnexBConverter() {
    if (bsf_) av_bsf_free((AVBSFContext**)&bsf_);
}

bool AnnexBConverter::open(const std::string& codecName, const std::vector<uint8_t>& extradata) {
    const char* bsfName = nullptr;
    int codecId = AV_CODEC_ID_NONE;
    if (codecName == "h264") {
        bsfName = "h264_mp4toannexb";
        codecId = AV_CODEC_ID_H264;
    } else if (codecName == "hevc") {
        bsfName = "hevc_mp4toannexb";
        codecId = AV_CODEC_ID_HEVC;
    } else {
        return false;
    }
    const AVBitStreamFilter* filter = av_bsf_get_by_name(bsfName);
    if (!filter) return false;
    AVBSFContext* ctx = nullptr;
    if (av_bsf_alloc(filter, &ctx) < 0 || !ctx) return false;
    ctx->par_in->codec_id = (enum AVCodecID)codecId;
    if (!extradata.empty()) {
        ctx->par_in->extradata = (uint8_t*)av_mallocz(extradata.size() + AV_INPUT_BUFFER_PADDING_SIZE);
        if (!ctx->par_in->extradata) {
            av_bsf_free(&ctx);
            return false;
        }
        std::memcpy(ctx->par_in->extradata, extradata.data(), extradata.size());
        ctx->par_in->extradata_size = (int)extradata.size();
    }
    // Packet timestamps are carried as nanoseconds end-to-end here.
    ctx->time_base_in = AVRational{1, 1000000000};
    ctx->time_base_out = AVRational{1, 1000000000};
    if (av_bsf_init(ctx) < 0) {
        av_bsf_free(&ctx);
        return false;
    }
    bsf_ = ctx;
    codec_ = codecName;
    extradata_ = extradata;
    return true;
}

bool AnnexBConverter::reset() {
    if (bsf_) {
        av_bsf_free((AVBSFContext**)&bsf_);
        bsf_ = nullptr;
    }
    if (codec_.empty()) return false;
    return open(codec_, extradata_);
}

bool AnnexBConverter::convert(const Packet& in, Packet& out) {
    AVBSFContext* ctx = (AVBSFContext*)bsf_;
    if (!ctx || !in.data) return false;
    AVPacket* pkt = av_packet_alloc();
    if (!pkt) return false;
    pkt->data = (uint8_t*)in.data->data();
    pkt->size = (int)in.size();
    pkt->pts = in.hasPts ? in.ptsNs : AV_NOPTS_VALUE;
    pkt->dts = in.hasDts ? in.dtsNs : AV_NOPTS_VALUE;
    pkt->duration = in.durationNs;
    pkt->flags = in.keyFrame ? AV_PKT_FLAG_KEY : 0;
    int rc = av_bsf_send_packet(ctx, pkt);
    av_packet_free(&pkt);
    if (rc < 0) return false;

    auto joined = std::make_unique<std::string>();
    AVPacket* opkt = av_packet_alloc();
    if (!opkt) return false;
    bool any = false;
    while (true) {
        rc = av_bsf_receive_packet(ctx, opkt);
        if (rc == AVERROR(EAGAIN) || rc == AVERROR_EOF) break;
        if (rc < 0) {
            av_packet_free(&opkt);
            return false;
        }
        if (opkt->data && opkt->size > 0) {
            joined->append((const char*)opkt->data, (size_t)opkt->size);
            any = true;
        }
        av_packet_unref(opkt);
    }
    av_packet_free(&opkt);
    if (!any) return false;
    out = in;
    out.data = std::shared_ptr<const std::string>(std::move(joined));
    return true;
}

} // namespace player

#endif // SILO_HAVE_FFMPEG
