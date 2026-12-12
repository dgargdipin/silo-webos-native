#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "player/packet_queue.hpp"

namespace player {

struct StreamInfo {
    int index = -1;
    StreamKind kind = StreamKind::Unknown;
    std::string codecName; // FFmpeg name, e.g. "h264", "aac", "ass", "subrip"
    int width = 0;
    int height = 0;
    int fpsRate = 0;  // avg_frame_rate (videoFpsValue for load esInfo)
    int fpsScale = 0; // avg_frame_rate denominator
    int sampleRate = 0;
    int profile = 0; // codecpar profile (e.g. AAC LC = 1)
    int channels = 0;
    int64_t durationNs = 0;
    std::vector<uint8_t> extradata; // codecpar extradata (for Annex-B bsf)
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

    bool open(const std::string& path, std::string& error);
    bool openUrl(const std::string& url, std::string& error); // libcurl range AVIO; SILO_HAVE_LIBCURL-guarded impl
    void close();
    bool isOpen() const;

    const std::vector<StreamInfo>& streams() const { return streams_; }
    const StreamInfo* findStream(StreamKind kind) const;
    int64_t durationNs() const { return durationNs_; }

    // Reads the next packet (any stream). Returns false at EOF or on
    // error; eof() distinguishes clean end from failure.
    bool readNext(Packet& out);
    bool eof() const { return eof_; }
    const std::string& error() const { return error_; }

    // Restrict returned audio packets to one stream (-1 = all audio).
    void selectAudioStream(int streamIndex) { selectedAudio_ = streamIndex; }

    // Seek to the nearest keyframe at/before targetNs (video stream
    // time base via AVSEEK_FLAG_BACKWARD). Returns false on failure.
    bool seekToNs(int64_t targetNs);

private:
    bool finishOpen(std::string& error);
    struct Impl;
    std::unique_ptr<Impl> impl_;
    std::vector<StreamInfo> streams_;
    int selectedAudio_ = -1;
    int64_t durationNs_ = 0;
    bool eof_ = false;
    std::string error_;
};

} // namespace player
