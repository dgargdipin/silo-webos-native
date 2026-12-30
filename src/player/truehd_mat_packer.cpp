#include "player/truehd_mat_packer.hpp"

#include <algorithm>
#include <array>
#include <cstring>

namespace player {
namespace {

constexpr std::uint32_t kFormatMajorSync = 0xF8726FBAu;
constexpr std::size_t kMatBufferLimit = TrueHdMatPacker::kMatFrameSize - 24; // MAT end code
constexpr std::size_t kMatPosMiddle = 30708 + TrueHdMatPacker::kBurstHeaderSize;

// IEC 61937-9 TrueHD burst preamble in LG webOS S16LE wire byte order:
// Kodi packs LE uint16 words {0xF872, 0x4E1F, 0x0016, 0xEFF0} and swaps all
// 16-bit payload words, then AudioBypassWebOS swaps every 16-bit word of the
// entire 61440-byte burst before pushing to appsrc. Net wire bytes are:
// big-endian preamble words + raw (unswapped) MAT 2.0 payload.
constexpr std::array<std::uint8_t, 8> kIecTrueHdHeaderWire = {
    0xF8, 0x72, // Pa = 0xF872
    0x4E, 0x1F, // Pb = 0x4E1F
    0x00, 0x16, // Pc = IEC61937_TYPE_TRUEHD (22)
    0xEF, 0xF0, // Pd = 61424 (0xEFF0)
};

constexpr std::array<std::uint8_t, 20> kMatStartCode = {
    0x07, 0x9E, 0x00, 0x03, 0x84, 0x01, 0x01, 0x01, 0x80, 0x00,
    0x56, 0xA5, 0x3B, 0xF4, 0x81, 0x83, 0x49, 0x80, 0x77, 0xE0,
};

constexpr std::array<std::uint8_t, 12> kMatMiddleCode = {
    0xC3, 0xC1, 0x42, 0x49, 0x3B, 0xFA, 0x82, 0x83, 0x49, 0x80, 0x77, 0xE0,
};

constexpr std::array<std::uint8_t, 24> kMatEndCode = {
    0xC3, 0xC2, 0xC0, 0xC4, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x97, 0x11, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};

std::uint16_t readBe16(const std::uint8_t* p) {
    return static_cast<std::uint16_t>((std::uint16_t(p[0]) << 8) | std::uint16_t(p[1]));
}

std::uint32_t readBe32(const std::uint8_t* p) {
    return (std::uint32_t(p[0]) << 24) | (std::uint32_t(p[1]) << 16) |
           (std::uint32_t(p[2]) << 8) | std::uint32_t(p[3]);
}

class BitReader {
public:
    BitReader(const std::uint8_t* data, std::size_t size)
        : data_(data), totalBits_(size * 8) {}

    bool skipBits(std::size_t n) {
        if (bitPos_ + n > totalBits_) {
            bitPos_ = totalBits_;
            return false;
        }
        bitPos_ += n;
        return true;
    }

    bool readBits(std::size_t n, std::uint32_t& out) {
        out = 0;
        if (n > 32 || bitPos_ + n > totalBits_) {
            bitPos_ = totalBits_;
            return false;
        }
        for (std::size_t i = 0; i < n; ++i) {
            const std::size_t byteIdx = bitPos_ >> 3;
            const std::size_t bitInByte = 7 - (bitPos_ & 7);
            out = (out << 1) | ((data_[byteIdx] >> bitInByte) & 1u);
            ++bitPos_;
        }
        return true;
    }

private:
    const std::uint8_t* data_ = nullptr;
    std::size_t totalBits_ = 0;
    std::size_t bitPos_ = 0;
};

struct TrueHdMajorSyncInfo {
    int rateBits = 0;
    std::uint16_t outputTiming = 0;
    bool outputTimingPresent = false;
    bool valid = false;
};

TrueHdMajorSyncInfo parseTrueHdMajorSync(const std::uint8_t* p, std::size_t size) {
    TrueHdMajorSyncInfo info;
    if (size < 32) return info;

    std::size_t majorSyncSize = 28;
    if (p[29] & 1u) {
        const std::size_t extSize = static_cast<std::size_t>(p[30] >> 4);
        majorSyncSize += 2 + extSize * 2;
    }
    if (4 + majorSyncSize > size) return info;

    BitReader bs(p + 4, size - 4);
    if (!bs.skipBits(32)) return info; // format_sync
    std::uint32_t rb = 0;
    if (!bs.readBits(4, rb)) return info;
    info.rateBits = static_cast<int>(rb);
    info.valid = true;

    if (!bs.skipBits(1 + 1 + 2 + 2 + 2 + 5 + 2 + 13 + 16 + 16 + 16 + 1 + 15))
        return info;
    std::uint32_t numSubstreams = 0;
    if (!bs.readBits(4, numSubstreams)) return info;
    if (!bs.skipBits(4 + (majorSyncSize - 17) * 8)) return info;

    for (std::uint32_t i = 0; i < numSubstreams; ++i) {
        std::uint32_t extraWord = 0;
        if (!bs.readBits(1, extraWord)) return info;
        if (!bs.skipBits(15)) return info;
        if (extraWord && !bs.skipBits(16)) return info;
    }

    for (std::uint32_t i = 0; i < numSubstreams; ++i) {
        std::uint32_t blockHeaderExists = 0;
        if (!bs.readBits(1, blockHeaderExists)) return info;
        if (blockHeaderExists) {
            std::uint32_t restartHeaderExists = 0;
            if (!bs.readBits(1, restartHeaderExists)) return info;
            if (restartHeaderExists) {
                if (!bs.skipBits(14)) return info; // restart_sync_word
                std::uint32_t timing = 0;
                if (bs.readBits(16, timing)) {
                    info.outputTiming = static_cast<std::uint16_t>(timing);
                    info.outputTimingPresent = true;
                }
            }
        }
        break;
    }

    return info;
}

std::uint32_t alignUp(std::uint32_t val, std::uint32_t align) {
    if (align == 0) return val;
    return (val + align - 1) & ~(align - 1);
}

} // namespace

TrueHdMatPacker::TrueHdMatPacker() {
    buffer_.reserve(kMatFrameSize);
}

void TrueHdMatPacker::reset() {
    state_ = {};
    buffer_.clear();
    bufferCount_ = 0;
    pendingPtsNs_ = -1;
    lastEmittedPtsNs_ = -1;
    outputQueue_.clear();
}

unsigned int TrueHdMatPacker::outputRate() const {
    return (state_.rateBits & 0x8) ? 176400u : 192000u;
}

void TrueHdMatPacker::popOutput() {
    if (!outputQueue_.empty()) outputQueue_.pop_front();
}

bool TrueHdMatPacker::pushAccessUnit(const std::uint8_t* data, std::size_t size,
                                     std::int64_t ptsNs) {
    if (!data || size < 10) return false;

    const bool isMajorSync = (readBe32(data + 4) == kFormatMajorSync);
    TrueHdMajorSyncInfo info;
    if (isMajorSync) {
        info = parseTrueHdMajorSync(data, size);
        const int parsedRate = info.valid ? info.rateBits : static_cast<int>(data[8] >> 4);
        if ((parsedRate & 0x7) > 2) return false; // invalid TrueHD rate shift
        state_.rateBits = parsedRate;
    } else if (!state_.prevFrameTimeValid) {
        // Wait for the first major sync access unit after open/seek.
        return false;
    }

    if (pendingPtsNs_ < 0 && ptsNs >= 0) pendingPtsNs_ = ptsNs;

    const std::uint16_t frameTime = readBe16(data + 2);
    const std::uint32_t shift = static_cast<std::uint32_t>(state_.rateBits & 0x7);
    const std::uint16_t frameSamples = static_cast<std::uint16_t>(40u << shift);
    const std::uint32_t bytesPerSampleTick = 64u >> shift;
    std::uint32_t spaceSize = 0;

    state_.outputTiming = static_cast<std::uint16_t>(state_.outputTiming + frameSamples);
    if (info.outputTimingPresent) {
        if (state_.outputTimingValid && info.outputTiming != state_.outputTiming) {
            state_.prevFrameTimeValid = false;
            spaceSize = static_cast<std::uint32_t>(frameSamples) * bytesPerSampleTick;

            std::uint32_t prevOutput =
                static_cast<std::uint16_t>(info.outputTiming - frameSamples);
            if (prevOutput < frameTime) prevOutput += 0x10000u;
            const std::int32_t currentOffset = static_cast<std::int32_t>(prevOutput - frameTime);
            if (state_.outputTimeOffset >= currentOffset) {
                state_.padding += static_cast<std::int32_t>(
                    (state_.outputTimeOffset - currentOffset) *
                    static_cast<std::int32_t>(bytesPerSampleTick));
            }
        }
        state_.outputTiming = info.outputTiming;
        state_.outputTimingValid = true;
    }

    if (state_.prevFrameTimeValid) {
        spaceSize = static_cast<std::uint32_t>(
                        static_cast<std::uint16_t>(frameTime - state_.prevFrameTime)) *
                    bytesPerSampleTick;
    }
    if (spaceSize < state_.prevMatFrameSize) {
        spaceSize = alignUp(state_.prevMatFrameSize, bytesPerSampleTick);
    }

    state_.padding += static_cast<std::int32_t>(spaceSize) -
                      static_cast<std::int32_t>(state_.prevMatFrameSize);

    // Guard against huge positive padding jumps on hard seek / corrupt stream.
    if (state_.padding > static_cast<std::int32_t>(kMatFrameSize * 5)) {
        state_ = {};
        state_.init = true;
        buffer_.clear();
        bufferCount_ = 0;
        pendingPtsNs_ = ptsNs >= 0 ? ptsNs : -1;
        return false;
    }

    if (state_.outputTimingValid) {
        std::uint32_t prevOutput =
            static_cast<std::uint16_t>(state_.outputTiming - frameSamples);
        if (prevOutput < frameTime) prevOutput += 0x10000u;
        state_.outputTimeOffset = static_cast<std::int32_t>(prevOutput - frameTime);
    }

    state_.prevFrameTime = frameTime;
    state_.prevFrameTimeValid = true;

    if (bufferCount_ == 0) {
        writeHeader();
        if (!state_.init) {
            state_.init = true;
            state_.matFrameSize = static_cast<std::uint32_t>(kMatStartCode.size());
        }
    }

    while (state_.padding > 0) {
        writePadding();
        if (bufferCount_ == kMatFrameSize) {
            flushPacket();
            writeHeader();
            if (ptsNs >= 0) pendingPtsNs_ = ptsNs;
        }
    }

    std::int32_t remaining = fillDataBuffer(data, static_cast<std::int32_t>(size), FillKind::Data);
    while (remaining > 0 || bufferCount_ == kMatFrameSize) {
        if (bufferCount_ == kMatFrameSize) {
            flushPacket();
            if (remaining > 0) {
                writeHeader();
                if (ptsNs >= 0) pendingPtsNs_ = ptsNs;
                remaining = fillDataBuffer(data + (size - static_cast<std::size_t>(remaining)),
                                           remaining, FillKind::Data);
            }
        } else {
            break;
        }
    }

    state_.prevMatFrameSize = state_.matFrameSize;
    state_.matFrameSize = 0;

    return !outputQueue_.empty();
}

void TrueHdMatPacker::writeHeader() {
    buffer_.assign(kMatFrameSize, 0);
    std::memcpy(buffer_.data(), kIecTrueHdHeaderWire.data(), kIecTrueHdHeaderWire.size());
    std::memcpy(buffer_.data() + kBurstHeaderSize, kMatStartCode.data(), kMatStartCode.size());

    const std::size_t headerSize = kBurstHeaderSize + kMatStartCode.size();
    bufferCount_ = headerSize;
    state_.matFrameSize += static_cast<std::uint32_t>(headerSize);

    if (state_.padding > 0) {
        if (state_.padding > static_cast<std::int32_t>(headerSize)) {
            state_.padding -= static_cast<std::int32_t>(headerSize);
            state_.matFrameSize = 0;
        } else {
            state_.matFrameSize = static_cast<std::uint32_t>(
                static_cast<std::int32_t>(headerSize) - state_.padding);
            state_.padding = 0;
        }
    }
}

void TrueHdMatPacker::writePadding() {
    if (state_.padding <= 0) return;
    const std::int32_t remaining = fillDataBuffer(nullptr, state_.padding, FillKind::Padding);
    if (remaining >= 0) {
        state_.padding = remaining;
        state_.matFrameSize = 0;
    } else {
        state_.padding = 0;
        state_.matFrameSize = static_cast<std::uint32_t>(-remaining);
    }
}

void TrueHdMatPacker::appendBytes(const std::uint8_t* data, std::size_t size, FillKind kind) {
    if (size == 0) return;
    if (kind == FillKind::Data && data != nullptr) {
        std::memcpy(buffer_.data() + bufferCount_, data, size);
    } else {
        std::memset(buffer_.data() + bufferCount_, 0, size);
    }
    state_.matFrameSize += static_cast<std::uint32_t>(size);
    bufferCount_ += size;
}

std::int32_t TrueHdMatPacker::fillDataBuffer(const std::uint8_t* data, std::int32_t size,
                                             FillKind kind) {
    if (bufferCount_ >= kMatBufferLimit || size <= 0) return size;

    std::int32_t remaining = size;

    if (bufferCount_ <= kMatPosMiddle &&
        bufferCount_ + static_cast<std::size_t>(size) > kMatPosMiddle) {
        const std::size_t bytesBefore = kMatPosMiddle - bufferCount_;
        appendBytes(data, bytesBefore, kind);
        remaining -= static_cast<std::int32_t>(bytesBefore);

        appendBytes(kMatMiddleCode.data(), kMatMiddleCode.size(), FillKind::Data);
        if (kind == FillKind::Padding)
            remaining -= static_cast<std::int32_t>(kMatMiddleCode.size());

        if (remaining > 0) {
            const std::uint8_t* nextData = (data != nullptr) ? (data + bytesBefore) : nullptr;
            remaining = fillDataBuffer(nextData, remaining, kind);
        }
        return remaining;
    }

    if (bufferCount_ + static_cast<std::size_t>(size) >= kMatBufferLimit) {
        const std::size_t bytesBefore = kMatBufferLimit - bufferCount_;
        appendBytes(data, bytesBefore, kind);
        remaining -= static_cast<std::int32_t>(bytesBefore);

        appendBytes(kMatEndCode.data(), kMatEndCode.size(), FillKind::Data);
        if (kind == FillKind::Padding)
            remaining -= static_cast<std::int32_t>(kMatEndCode.size());
        return remaining;
    }

    appendBytes(data, static_cast<std::size_t>(size), kind);
    return 0;
}

void TrueHdMatPacker::flushPacket() {
    if (bufferCount_ == 0) return;

    const unsigned int rate = outputRate();
    // One 61,440-byte MAT frame holds 24 TrueHD access units = 960 samples @ 48kHz
    // (or 3840 8ch-16bit frames @ 192kHz) = 20,000,000 ns (or 21,768,707 ns @ 44.1kHz).
    const std::int64_t burstDurationNs = (rate == 192000u) ? 20'000'000LL : 21'768'707LL;
    std::int64_t pts = pendingPtsNs_;
    if (pts < 0 && lastEmittedPtsNs_ >= 0) {
        pts = lastEmittedPtsNs_ + burstDurationNs;
    }
    if (pts >= 0) lastEmittedPtsNs_ = pts;
    pendingPtsNs_ = -1;

    OutputFrame out;
    out.bytes = std::move(buffer_);
    out.ptsNs = pts;
    out.outputRate = rate;
    outputQueue_.push_back(std::move(out));

    buffer_.clear();
    bufferCount_ = 0;
}

} // namespace player
