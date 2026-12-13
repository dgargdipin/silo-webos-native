#include "player/bitstream.hpp"

#include <cstring>
#include <vector>

namespace player {

std::string stripHevcHdr10PlusSei(const std::string& annexb) {
    struct Nal { size_t begin, end; };
    std::vector<Nal> nals;
    for (size_t i = 0; i + 2 < annexb.size(); ++i) {
        if ((unsigned char)annexb[i] == 0 && (unsigned char)annexb[i + 1] == 0 &&
            (unsigned char)annexb[i + 2] == 1) {
            if (!nals.empty()) nals.back().end = (i > 0 && (unsigned char)annexb[i - 1] == 0 && nals.back().begin < i - 1) ? i - 1 : i;
            nals.push_back({i + 3, annexb.size()});
            i += 2;
        }
    }
    static const unsigned char kHdr10PlusId[] = {0xB5, 0x00, 0x3C, 0x00, 0x01};
    // SEI payloads are RBSP: emulation-prevention bytes (00 00 03) must be
    // removed before parsing lengths and inserted back when emitting.
    auto unescape = [](const unsigned char* d, size_t n) {
        std::string out;
        for (size_t i = 0; i < n; ++i) {
            if (i + 2 < n && d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 3) {
                out.append("\0\0", 2);
                i += 2;
            } else {
                out.push_back((char)d[i]);
            }
        }
        return out;
    };
    auto escapeInto = [](std::string& out, const std::string& rbsp) {
        int zeros = 0;
        for (unsigned char c : rbsp) {
            if (zeros >= 2 && c <= 3) { out.push_back(3); zeros = 0; }
            out.push_back((char)c);
            zeros = (c == 0) ? zeros + 1 : 0;
        }
    };
    std::string out;
    bool changed = false;
    auto emit = [&](const char* p, size_t n) { out.append("\x00\x00\x00\x01", 4); out.append(p, n); };
    for (const auto& nal : nals) {
        const auto* d = (const unsigned char*)annexb.data() + nal.begin;
        const size_t len = nal.end > nal.begin ? nal.end - nal.begin : 0;
        const int type = len >= 2 ? ((d[0] >> 1) & 0x3F) : -1;
        if (type != 39) { emit((const char*)d, len); continue; } // not SEI prefix
        const std::string rbsp = unescape(d + 2, len - 2);
        std::string keptRbsp;
        size_t off = 0;
        bool dropped = false;
        bool sawTrailing = false;
        while (off < rbsp.size()) {
            // Trailing bits are only recognized at a MESSAGE BOUNDARY: a
            // payload overrun can otherwise leave the cursor on a final 0x80.
            if ((unsigned char)rbsp[off] == 0x80 && off + 1 == rbsp.size()) {
                sawTrailing = true;
                break;
            }
            size_t payloadType = 0;
            while (off < rbsp.size() && (unsigned char)rbsp[off] == 0xFF) { payloadType += 255; ++off; }
            if (off >= rbsp.size()) break;
            payloadType += (unsigned char)rbsp[off++];
            size_t payloadSize = 0;
            while (off < rbsp.size() && (unsigned char)rbsp[off] == 0xFF) { payloadSize += 255; ++off; }
            if (off >= rbsp.size()) break;
            payloadSize += (unsigned char)rbsp[off++];
            if (off + payloadSize > rbsp.size()) break;
            const bool hdr10plus = payloadType == 4 && payloadSize >= sizeof(kHdr10PlusId) &&
                std::memcmp(rbsp.data() + off, kHdr10PlusId, sizeof(kHdr10PlusId)) == 0;
            if (hdr10plus) {
                dropped = true;
            } else {
                size_t t = payloadType, s2 = payloadSize;
                while (t >= 255) { keptRbsp += '\xFF'; t -= 255; }
                keptRbsp += (char)t;
                while (s2 >= 255) { keptRbsp += '\xFF'; s2 -= 255; }
                keptRbsp += (char)s2;
                keptRbsp.append(rbsp, off, payloadSize);
            }
            off += payloadSize;
        }
        // A malformed/truncated SEI must never be partially rewritten:
        // only rewrite when parsing reached the RBSP trailing bits at a
        // message boundary (exhaustion inside a field is truncation).
        const bool complete = sawTrailing;
        if (!dropped || !complete) { emit((const char*)d, len); continue; }
        changed = true;
        if (!keptRbsp.empty()) {
            keptRbsp += (char)0x80;
            std::string nalOut((const char*)d, 2); // NAL header is never escaped
            escapeInto(nalOut, keptRbsp);
            emit(nalOut.data(), nalOut.size());
        }
    }
    return changed ? out : annexb;
}
std::string stripHevcDolbyVisionNals(const std::string& annexb) {
    struct Nal { size_t begin, end; };
    std::vector<Nal> nals;
    for (size_t i = 0; i + 2 < annexb.size(); ++i) {
        if ((unsigned char)annexb[i] == 0 && (unsigned char)annexb[i + 1] == 0 &&
            (unsigned char)annexb[i + 2] == 1) {
            if (!nals.empty()) nals.back().end =
                (i > 0 && (unsigned char)annexb[i - 1] == 0 && nals.back().begin < i - 1) ? i - 1 : i;
            nals.push_back({i + 3, annexb.size()});
            i += 2;
        }
    }
    std::string out;
    bool changed = false;
    for (const auto& nal : nals) {
        const auto* d = (const unsigned char*)annexb.data() + nal.begin;
        const size_t len = nal.end > nal.begin ? nal.end - nal.begin : 0;
        const int type = len >= 2 ? ((d[0] >> 1) & 0x3F) : -1;
        if (type == 62 || type == 63) { changed = true; continue; } // RPU / EL
        out.append("\x00\x00\x00\x01", 4);
        out.append((const char*)d, len);
    }
    return changed ? out : annexb;
}
} // namespace player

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

namespace {

// The container's codec configuration is the framing proof: hvcC/avcC records
// carry configurationVersion 1, Annex-B parameter sets open with a start code.
bool startsWithStartCode(const std::vector<uint8_t>& e) {
    return e.size() >= 4 && e[0] == 0 && e[1] == 0 &&
           (e[2] == 1 || (e[2] == 0 && e[3] == 1));
}

// A complete Annex-B access unit: it starts with a start code, every NAL unit
// carries at least its 2-byte header, and no header sets the forbidden bit.
// Length-prefixed bytes are not rejected by shape alone (a 256-byte first NALU
// opens 00 00 01 00), which is why framing also has to be proven by
// configuration before this validation runs.
bool validAnnexB(const std::string& b) {
    const auto* d = (const unsigned char*)b.data();
    const size_t n = b.size();
    if (n < 4 || d[0] != 0 || d[1] != 0) return false;
    size_t i = 0;
    if (d[2] == 1) i = 3;
    else if (d[2] == 0 && d[3] == 1) i = 4;
    else return false;
    while (true) {
        size_t next = n;
        for (size_t j = i; j + 2 < n; ++j) {
            if (d[j] == 0 && d[j + 1] == 0 && d[j + 2] == 1) {
                next = j;
                break;
            }
        }
        if (next - i < 2) return false;      // no room for the NAL header
        if ((d[i] & 0x80) != 0) return false; // forbidden_zero_bit must be clear
        if (next == n) return true;
        i = next + 3;
    }
}

} // namespace

bool AnnexBConverter::open(const std::string& codecName, const std::vector<uint8_t>& extradata) {
    // Any open() attempt drops the previous context first: on failure the
    // converter is inactive and cannot pretend to have converted.
    if (bsf_) av_bsf_free((AVBSFContext**)&bsf_);
    annexBInput_ = false;
    lastGrowthBytes_ = -1;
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
    // Ambiguous framing is a failure, not a pass-through: without hvcC/avcC
    // or start-code parameter sets the bytes cannot be classified.
    const bool annexb = startsWithStartCode(extradata);
    if (!annexb && (extradata.empty() || extradata[0] != 1)) return false;
    if (annexb) {
        codec_ = codecName;
        extradata_ = extradata;
        annexBInput_ = true;
        return true;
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
    if (codec_.empty()) return false;
    // codec_/extradata_ alias the arguments; open() only assigns them on
    // success, so the stored parameters survive a failed reopen.
    return open(codec_, extradata_);
}

bool AnnexBConverter::convert(const Packet& in, Packet& out) {
    lastGrowthBytes_ = -1;
    if (!in.data || in.size() == 0) return false;
    if (annexBInput_) {
        // Framing is proven by configuration: validate the packet as a whole
        // Annex-B unit and pass it through unchanged (metadata included).
        std::string bytes = *in.data;
        if (!validAnnexB(bytes)) return false;
        if (codec_ == "hevc") {
            if (stripHdr10_) bytes = stripHevcHdr10PlusSei(bytes);
            if (stripDv_) bytes = stripHevcDolbyVisionNals(bytes);
            if (bytes.empty()) return false;
        }
        lastGrowthBytes_ = (int64_t)bytes.size() - (int64_t)in.size();
        out = in;
        out.data = std::make_shared<const std::string>(std::move(bytes));
        return true;
    }
    AVBSFContext* ctx = (AVBSFContext*)bsf_;
    // av_bsf_send_packet treats a NULL/0-size packet as an EOF flush that
    // poisons the context, so empty input is rejected here explicitly.
    if (!ctx || in.size() > (size_t)INT32_MAX) return false;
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
    if (!any || !validAnnexB(*joined)) return false;
    if (codec_ == "hevc") {
        // Metadata removal is opt-in: ordinary playback keeps HDR10+ SEI and
        // DV RPU/EL NALs exactly as the file carries them.
        if (stripHdr10_) *joined = stripHevcHdr10PlusSei(*joined);
        if (stripDv_) *joined = stripHevcDolbyVisionNals(*joined);
        // A strip policy that leaves no NAL at all produced no elementary
        // data; that is a failure, not an empty-but-converted packet.
        if (joined->empty()) return false;
    }
    lastGrowthBytes_ = (int64_t)joined->size() - (int64_t)in.size();
    out = in;
    out.data = std::shared_ptr<const std::string>(std::move(joined));
    return true;
}

} // namespace player

#endif // SILO_HAVE_FFMPEG
