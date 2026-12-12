#include "player/demuxer.hpp"

#ifdef SILO_HAVE_FFMPEG

#define __STDC_CONSTANT_MACROS
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/mem.h>
}

#include <utility>

namespace player {
namespace {

int64_t rescaleToNs(int64_t value, AVRational timeBase) {
    if (value == AV_NOPTS_VALUE) return 0;
    const AVRational kNs{1, 1000000000};
    return av_rescale_q(value, timeBase, kNs);
}

} // namespace

struct Demuxer::Impl {
    AVFormatContext* fmt = nullptr;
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
        avformat_close_input(&impl_->fmt);
    }
    streams_.clear();
    durationNs_ = 0;
    eof_ = false;
}

bool Demuxer::open(const std::string& path, std::string& error) {
    close();
    error_.clear();
    AVFormatContext* fmt = nullptr;
    int rc = avformat_open_input(&fmt, path.c_str(), nullptr, nullptr);
    if (rc < 0 || !fmt) {
        char buf[256];
        av_strerror(rc, buf, sizeof(buf));
        error = "avformat_open_input failed: " + std::string(buf);
        error_ = error;
        return false;
    }
    impl_->fmt = fmt;
    rc = avformat_find_stream_info(fmt, nullptr);
    if (rc < 0) {
        char buf[256];
        av_strerror(rc, buf, sizeof(buf));
        error = "avformat_find_stream_info failed: " + std::string(buf);
        error_ = error;
        close();
        return false;
    }
    durationNs_ = fmt->duration != AV_NOPTS_VALUE
                      ? av_rescale_q(fmt->duration, AVRational{1, AV_TIME_BASE}, AVRational{1, 1000000000})
                      : 0;
    streams_.clear();
    for (unsigned i = 0; i < fmt->nb_streams; ++i) {
        const AVStream* st = fmt->streams[i];
        const AVCodecParameters* par = st->codecpar;
        StreamInfo info;
        info.index = (int)i;
        switch (par->codec_type) {
            case AVMEDIA_TYPE_VIDEO: info.kind = StreamKind::Video; break;
            case AVMEDIA_TYPE_AUDIO: info.kind = StreamKind::Audio; break;
            case AVMEDIA_TYPE_SUBTITLE: info.kind = StreamKind::Subtitle; break;
            default: info.kind = StreamKind::Unknown; break;
        }
        const char* name = avcodec_get_name(par->codec_id);
        info.codecName = name ? name : "";
        info.width = par->width;
        info.height = par->height;
        info.sampleRate = par->sample_rate;
        info.profile = par->profile;
        info.channels = par->ch_layout.nb_channels;
        info.durationNs = rescaleToNs(st->duration, st->time_base);
        if (par->extradata && par->extradata_size > 0)
            info.extradata.assign(par->extradata, par->extradata + par->extradata_size);
        streams_.push_back(std::move(info));
    }
    return true;
}

bool Demuxer::readNext(Packet& out) {
    if (!isOpen() || eof_) return false;
    while (true) {
    AVPacket* pkt = av_packet_alloc();
    if (!pkt) {
        error_ = "av_packet_alloc failed";
        return false;
    }
    int rc = av_read_frame(impl_->fmt, pkt);
    if (rc < 0) {
        av_packet_free(&pkt);
        if (rc == AVERROR_EOF) {
            eof_ = true;
            return false;
        }
        char buf[256];
        av_strerror(rc, buf, sizeof(buf));
        error_ = "av_read_frame failed: " + std::string(buf);
        return false;
    }
    const AVStream* st = impl_->fmt->streams[pkt->stream_index];
    if (selectedAudio_ >= 0 && st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO &&
        pkt->stream_index != selectedAudio_) {
        av_packet_free(&pkt);
        continue;
    }
    Packet p;
    const StreamInfo* info = nullptr;
    for (const auto& s : streams_)
        if (s.index == pkt->stream_index) info = &s;
    p.kind = info ? info->kind : StreamKind::Unknown;
    p.streamIndex = pkt->stream_index;
    p.hasPts = pkt->pts != AV_NOPTS_VALUE;
    p.hasDts = pkt->dts != AV_NOPTS_VALUE;
    p.ptsNs = rescaleToNs(pkt->pts, st->time_base);
    p.dtsNs = rescaleToNs(pkt->dts, st->time_base);
    p.durationNs = pkt->duration > 0 ? rescaleToNs(pkt->duration, st->time_base) : 0;
    p.keyFrame = (pkt->flags & AV_PKT_FLAG_KEY) != 0;
    auto bytes = std::make_unique<std::string>();
    if (pkt->size > 0 && pkt->data) bytes->assign((const char*)pkt->data, (size_t)pkt->size);
    p.data = std::shared_ptr<const std::string>(std::move(bytes));
    av_packet_free(&pkt);
    out = std::move(p);
    return true;
    } // while(true): skip non-selected audio packets
}

bool Demuxer::seekToNs(int64_t targetNs) {
    if (!isOpen()) {
        error_ = "seek on closed demuxer";
        return false;
    }
    const StreamInfo* video = findStream(StreamKind::Video);
    const int streamIndex = video ? video->index : -1;
    const AVStream* st = streamIndex >= 0 ? impl_->fmt->streams[streamIndex] : nullptr;
    int64_t ts = 0;
    if (st) {
        ts = av_rescale_q(targetNs, AVRational{1, 1000000000}, st->time_base);
    }
    int rc = av_seek_frame(impl_->fmt, streamIndex, ts, AVSEEK_FLAG_BACKWARD);
    if (rc < 0) {
        char buf[256];
        av_strerror(rc, buf, sizeof(buf));
        error_ = "av_seek_frame failed: " + std::string(buf);
        return false;
    }
    eof_ = false;
    return true;
}

} // namespace player

#endif // SILO_HAVE_FFMPEG
