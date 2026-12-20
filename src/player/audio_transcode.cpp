#include "player/audio_transcode.hpp"

#if defined(SILO_HAVE_FFMPEG) && defined(SILO_HAVE_SWRESAMPLE)

#define __STDC_CONSTANT_MACROS
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/avutil.h>
#include <libavutil/channel_layout.h>
#include <libavutil/frame.h>
#include <libavutil/mem.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>
}

#include <cstdio>
#include <cstring>

namespace player {

struct AudioTranscoder::Impl {
    bool ready = false;
    AVCodecContext* dec = nullptr;
    AVCodecContext* enc = nullptr;
    SwrContext* swr = nullptr;
    AVFrame* frame = nullptr;
    int64_t nextPts = 0;
    int outRate = 48000;
    std::vector<std::vector<float>> acc; // planar float backlog (encoder frame_size chunks)
    int64_t accPts = 0;
};

AudioTranscoder::AudioTranscoder() : impl_(std::make_unique<Impl>()) {}
AudioTranscoder::~AudioTranscoder() {
    if (impl_) {
        if (impl_->dec) avcodec_free_context(&impl_->dec);
        if (impl_->enc) avcodec_free_context(&impl_->enc);
        if (impl_->swr) swr_free(&impl_->swr);
        if (impl_->frame) av_frame_free(&impl_->frame);
    }
}

bool AudioTranscoder::active() const { return impl_ && impl_->ready; }

bool AudioTranscoder::open(const std::string& sourceCodecName, int sampleRate, int channels,
                           const std::vector<uint8_t>& extradata) {
    const AVCodec* decoder = avcodec_find_decoder_by_name(sourceCodecName.c_str());
    if (!decoder) { // e.g. FFmpeg 8 registers DTS decoder as "dca", codec name is "dts"
        if (const AVCodecDescriptor* d = avcodec_descriptor_get_by_name(sourceCodecName.c_str()))
            decoder = avcodec_find_decoder(d->id);
    }
    const AVCodec* encoder = avcodec_find_encoder_by_name("ac3");
    if (!decoder || !encoder) return false;
    impl_->dec = avcodec_alloc_context3(decoder);
    impl_->enc = avcodec_alloc_context3(encoder);
    if (!impl_->dec || !impl_->enc) return false;
    if (!extradata.empty()) {
        impl_->dec->extradata =
            static_cast<uint8_t*>(av_mallocz(extradata.size() + AV_INPUT_BUFFER_PADDING_SIZE));
        if (!impl_->dec->extradata) return false;
        std::memcpy(impl_->dec->extradata, extradata.data(), extradata.size());
        impl_->dec->extradata_size = static_cast<int>(extradata.size());
    }
    if (sampleRate > 0) impl_->dec->sample_rate = sampleRate;
    if (channels > 0) av_channel_layout_default(&impl_->dec->ch_layout, channels);
    if (avcodec_open2(impl_->dec, decoder, nullptr) < 0) {
        std::fprintf(stderr, "tc: decoder open failed for %s\n", sourceCodecName.c_str());
        return false;
    }

    // AC3 only supports 32000, 44100, and 48000 Hz (same rule as Kodi).
    impl_->outRate = (sampleRate == 32000 || sampleRate == 44100 || sampleRate == 48000)
                         ? sampleRate
                         : 48000;
    const int outChannels = channels >= 6 ? 6 : (channels > 0 ? channels : 2);
    AVChannelLayout layout;
    av_channel_layout_default(&layout, outChannels);
    impl_->enc->sample_rate = impl_->outRate;
    impl_->enc->ch_layout = layout;
    impl_->enc->bit_rate = outChannels > 2 ? 384000 : 192000;
    impl_->enc->time_base = AVRational{1, impl_->outRate};
    impl_->enc->sample_fmt = AV_SAMPLE_FMT_FLTP; // native ac3 is float-only
    std::fprintf(stderr, "tc: enc pre-open src=%s nb=%d order=%d mask=%lu fmt=%d rate=%d br=%lld\n",
                 sourceCodecName.c_str(), impl_->enc->ch_layout.nb_channels,
                 (int)impl_->enc->ch_layout.order, (unsigned long)impl_->enc->ch_layout.u.mask,
                 (int)impl_->enc->sample_fmt, impl_->outRate,
                 static_cast<long long>(impl_->enc->bit_rate));
    { int rc = avcodec_open2(impl_->enc, encoder, nullptr);
      if (rc < 0) { char b[128]; av_strerror(rc, b, sizeof(b));
        std::fprintf(stderr, "tc: encoder open failed rate=%d ch=%d fmt=%d: %s\n", impl_->outRate, impl_->enc->ch_layout.nb_channels, (int)impl_->enc->sample_fmt, b);
        return false; } }
    impl_->frame = av_frame_alloc();
    if (!impl_->frame) return false;
    impl_->ready = true;
    return true;
}

void AudioTranscoder::reset() {
    if (!impl_) return;
    if (impl_->dec) avcodec_flush_buffers(impl_->dec);
    if (impl_->enc) avcodec_flush_buffers(impl_->enc);
    if (impl_->swr) {
        swr_free(&impl_->swr);
        impl_->swr = nullptr;
    }
    impl_->acc.clear();
    impl_->accPts = 0;
    impl_->nextPts = 0;
}

bool AudioTranscoder::transcode(const Packet& in, std::vector<Packet>& out) {
    if (!active() || !in.data) return false;
    AVPacket* pkt = av_packet_alloc();
    if (!pkt) return false;
    pkt->data = (uint8_t*)in.data->data();
    pkt->size = (int)in.size();
    const int64_t inPtsNs = in.hasPts ? in.ptsNs : (in.hasDts ? in.dtsNs : -1);
    pkt->pts = inPtsNs >= 0 ? inPtsNs * impl_->outRate / 1000000000LL : AV_NOPTS_VALUE;
    pkt->dts = pkt->pts;
    if (avcodec_send_packet(impl_->dec, pkt) < 0) { av_packet_free(&pkt); return false; }
    av_packet_free(&pkt);

    bool any = false;
    while (true) {
        int rc = avcodec_receive_frame(impl_->dec, impl_->frame);
        if (rc == AVERROR(EAGAIN) || rc == AVERROR_EOF) break;
        if (rc < 0) return false;
        AVFrame* f = impl_->frame;
        AVChannelLayout outLayout = f->ch_layout;
        if (!impl_->swr) {
            impl_->swr = swr_alloc();
            av_opt_set_chlayout(impl_->swr, "out_chlayout", &impl_->enc->ch_layout, 0);
            av_opt_set_int(impl_->swr, "out_sample_rate", impl_->outRate, 0);
            av_opt_set_sample_fmt(impl_->swr, "out_sample_fmt", impl_->enc->sample_fmt, 0);
            av_opt_set_chlayout(impl_->swr, "in_chlayout", &f->ch_layout, 0);
            av_opt_set_int(impl_->swr, "in_sample_rate", f->sample_rate, 0);
            av_opt_set_sample_fmt(impl_->swr, "in_sample_fmt", (AVSampleFormat)f->format, 0);
            if (!impl_->swr || swr_init(impl_->swr) < 0) return false;
        }
        AVFrame* rf = av_frame_alloc();
        rf->format = impl_->enc->sample_fmt;
        rf->sample_rate = impl_->outRate;
        rf->ch_layout = impl_->enc->ch_layout;
        rf->nb_samples = (int)swr_get_out_samples(impl_->swr, f->nb_samples);
        if (av_frame_get_buffer(rf, 0) < 0) { av_frame_free(&rf); return false; }
        int converted = swr_convert(impl_->swr, rf->data, rf->nb_samples,
                                    (const uint8_t**)f->data, f->nb_samples);
        if (converted <= 0) { av_frame_free(&rf); continue; }
        const int nch = rf->ch_layout.nb_channels;
        if (impl_->acc.empty()) {
            impl_->acc.assign(nch, {});
            impl_->accPts = f->pts != AV_NOPTS_VALUE ? f->pts : impl_->nextPts;
        }
        for (int c = 0; c < nch; ++c)
            impl_->acc[c].insert(impl_->acc[c].end(), (const float*)rf->data[c], (const float*)rf->data[c] + converted);
        av_frame_free(&rf);
        const int frameSize = impl_->enc->frame_size > 0 ? impl_->enc->frame_size : 1536;
        while ((int)impl_->acc[0].size() >= frameSize) {
            AVFrame* ef = av_frame_alloc();
            ef->format = impl_->enc->sample_fmt;
            ef->sample_rate = impl_->outRate;
            ef->ch_layout = impl_->enc->ch_layout;
            ef->nb_samples = frameSize;
            ef->pts = impl_->accPts;
            if (av_frame_get_buffer(ef, 0) >= 0) {
                for (int c = 0; c < nch; ++c)
                    std::memcpy(ef->data[c], impl_->acc[c].data(), frameSize * sizeof(float));
                if (avcodec_send_frame(impl_->enc, ef) >= 0) {
                    AVPacket* opkt = av_packet_alloc();
                    while (avcodec_receive_packet(impl_->enc, opkt) == 0) {
                        auto bytes = std::make_unique<std::string>((const char*)opkt->data, (size_t)opkt->size);
                        Packet outPkt;
                        outPkt.kind = StreamKind::Audio;
                        outPkt.streamIndex = in.streamIndex;
                        outPkt.hasPts = true;
                        outPkt.ptsNs = impl_->accPts * 1000000000LL / impl_->outRate;
                        outPkt.hasDts = true;
                        outPkt.dtsNs = outPkt.ptsNs;
                        outPkt.durationNs = frameSize * 1000000000LL / impl_->outRate;
                        outPkt.keyFrame = true;
                        outPkt.data = std::shared_ptr<const std::string>(std::move(bytes));
                        out.push_back(std::move(outPkt));
                        any = true;
                        av_packet_unref(opkt);
                    }
                    av_packet_free(&opkt);
                }
            }
            av_frame_free(&ef);
            for (int c = 0; c < nch; ++c)
                impl_->acc[c].erase(impl_->acc[c].begin(), impl_->acc[c].begin() + frameSize);
            impl_->accPts += frameSize;
            impl_->nextPts = impl_->accPts;
        }
        av_frame_unref(f);
    }
    return any || true; // zero output is valid (encoder delay)
}

} // namespace player

#endif // SILO_HAVE_FFMPEG
