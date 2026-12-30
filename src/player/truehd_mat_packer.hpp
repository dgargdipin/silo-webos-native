#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <vector>

namespace player {

// Packs raw demuxed Dolby TrueHD access units into wire-ready 61,440-byte
// IEC 61937 + Dolby MAT 2.0 frames formatted directly for LG webOS audiosink
// (S16LE: big-endian IEC61937 preamble words + native-order MAT 2.0 payload).
//
// Handles dynamic frame-time padding and seamless-branch output-timing
// discontinuities (matching Kodi PackerMAT / LAV Filters BitstreamMAT).
class TrueHdMatPacker {
public:
    static constexpr std::size_t kBurstHeaderSize = 8;
    static constexpr std::size_t kMatFrameSize = 61440;
    static constexpr unsigned int kOutputChannels = 8;

    struct OutputFrame {
        std::vector<std::uint8_t> bytes; // always kMatFrameSize (61440) bytes
        std::int64_t ptsNs = -1;
        unsigned int outputRate = 192000;
    };

    TrueHdMatPacker();

    void reset();

    // Feed one raw TrueHD access unit. Returns true if one or more complete
    // 61,440-byte MAT frames are ready in the output queue.
    bool pushAccessUnit(const std::uint8_t* data, std::size_t size, std::int64_t ptsNs);

    bool hasOutput() const { return !outputQueue_.empty(); }
    const OutputFrame& frontOutput() const { return outputQueue_.front(); }
    void popOutput();

    unsigned int outputRate() const;
    int rateBits() const { return state_.rateBits; }
    bool hasMajorSync() const { return state_.prevFrameTimeValid; }

private:
    enum class FillKind { Data, Padding };

    struct State {
        bool init = false;
        int rateBits = 0; // 0=48kHz, 1=96kHz, 2=192kHz, 8=44.1kHz, 9=88.2kHz, 10=176.4kHz
        std::uint16_t prevFrameTime = 0;
        bool prevFrameTimeValid = false;
        std::uint32_t prevMatFrameSize = 0;
        std::uint32_t matFrameSize = 0;
        std::int32_t padding = 0;
        std::uint16_t outputTiming = 0;
        bool outputTimingValid = false;
        std::int32_t outputTimeOffset = 0;
    };

    void writeHeader();
    void writePadding();
    void appendBytes(const std::uint8_t* data, std::size_t size, FillKind kind);
    std::int32_t fillDataBuffer(const std::uint8_t* data, std::int32_t size, FillKind kind);
    void flushPacket();

    State state_;
    std::vector<std::uint8_t> buffer_;
    std::size_t bufferCount_ = 0;
    std::int64_t pendingPtsNs_ = -1;
    std::int64_t lastEmittedPtsNs_ = -1;
    std::deque<OutputFrame> outputQueue_;
};

} // namespace player
