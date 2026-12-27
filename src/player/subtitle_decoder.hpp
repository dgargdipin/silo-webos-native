#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "player/packet_queue.hpp"

namespace player {

struct StreamInfo;

// One ASS event in ass_process_chunk format (Matroska block:
// ReadOrder,Layer,Style,Name,MarginL,MarginR,MarginV,Effect,Text),
// normalized from whatever the FFmpeg decoder emitted (ass/ssa
// rects are already in this format; text decoders may emit full
// "Dialogue: ..." lines, converted here). Feed verbatim to
// ass_process_chunk(track, ass.data(), ass.size(), startMs,
// durationMs). Never call ass_flush_events on the track: it
// discards ALL buffered events (Kodi uses it only on seek).
struct SubtitleTextChunk {
    std::string ass;
    int64_t startMs = 0;
    int64_t durationMs = 0;
};

// One paletted bitmap rect (pgssub/dvdsub/xsub/dvbsub) converted to
// straight RGBA, ready for Surface::setOverlay(rgba, w, h, x, y).
struct SubtitleBitmapRect {
    int x = 0, y = 0, w = 0, h = 0;
    int sourceWidth = 0, sourceHeight = 0; // decoder canvas size (e.g. PGS PCS 1920x1080)
    std::vector<uint8_t> rgba; // w*h*4
    int64_t startMs = 0;
    int64_t durationMs = 0;
};

struct DecodedSubtitle {
    std::vector<SubtitleTextChunk> text;
    std::vector<SubtitleBitmapRect> bitmaps;
    // HDMV PGS signals end-of-cue with an empty display set (num_rects == 0)
    // and replaces prior open-ended display sets at each new presentation time.
    bool clearsBitmap = false;
    bool replacesBitmap = false;
    int64_t clearMs = 0;
};

// Wraps one FFmpeg subtitle decoder for a single demuxed stream.
// decode() takes a demuxer Packet (ptsNs/durationNs already rescaled to
// ns by Demuxer) and returns ASS chunks for text codecs, bitmap rects
// for bitmap codecs. Compiled with SILO_HAVE_FFMPEG (callers guard the
// same way as Demuxer); without FFmpeg, open() always fails.
class SubtitleDecoder {
public:
    SubtitleDecoder();
    ~SubtitleDecoder();
    SubtitleDecoder(const SubtitleDecoder&) = delete;
    SubtitleDecoder& operator=(const SubtitleDecoder&) = delete;

    // Whether this build has a subtitle decoder for the stream's codec. Costs a
    // codec lookup and allocates nothing: it is the cheap refusal a caller makes
    // on its own thread, while the decoder context is opened by whoever owns it.
    static bool supported(const StreamInfo& stream, std::string& detail);
    // True for the codecs that decode to bitmap rects; false for the text codecs
    // a renderer has to draw with a face. Cheap enough for the frame thread,
    // which decides with it whether a selection has anything to draw with.
    static bool isBitmapCodecName(const std::string& codecName);
    bool open(const StreamInfo& stream, std::string& error);
    void close();
    bool isOpen() const;

    // True when the codec decodes to bitmap rects (pgssub/dvdsub/xsub/
    // dvbsub); false for text codecs (ass/ssa/srt/subrip/webvtt/...).
    bool isBitmapCodec() const { return bitmapCodec_; }
    const std::string& codecName() const { return codecName_; }
    uint64_t packetsDecoded() const { return packetsDecoded_; }
    uint64_t packetsSkipped() const { return packetsSkipped_; }

    // Returns false only on hard error (no decoder / alloc failure);
    // a packet that yields no output still returns true with `out` empty
    // (e.g. PGS display sets, empty cues).
    bool decode(const Packet& pkt, DecodedSubtitle& out);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    std::string codecName_;
    bool bitmapCodec_ = false;
    uint64_t packetsDecoded_ = 0;
    uint64_t packetsSkipped_ = 0;
};

} // namespace player
