#pragma once

#include <cstdint>
#include <deque>
#include <functional>
#include <string>
#include <vector>

#include "player/packet_queue.hpp"

extern "C" {
struct FelShvc;
}

namespace player {

// Extracts Annex-B HEVC parameter-set NAL units (VPS=32, SPS=33, PPS=34) from
// an Annex-B access unit, normalized with 4-byte 00 00 00 01 start codes.
std::vector<uint8_t> extractHevcAnnexBParamSets(const uint8_t* data, size_t size);

// Stateful session wrapper around LGPL-2.1 felshvc (single-track Annex-B
// Dolby Vision Profile 7 BL+EL+RPU -> 2-layer SHVC + P8.1 RPU).
//
// Guarantees:
//  - Startup buffering (up to kMaxStartupPackets): raw input packets are
//    retained until felshvc emits its first unit with unit.fel == true AND
//    the caller's armFn() succeeds (installing the GStreamer h265parse bypass
//    and setting shvc-layer="el").
//  - Fail-closed fallback: if felshvc rejects the stream, detects MEL
//    (unit.fel == false), exceeds kMaxStartupPackets without arming, or
//    armFn() returns false, all buffered startup packets are queued intact
//    in pendingOut_ so playback continues seamlessly on the raw P7 route.
//  - Zero-drop BufferFull backpressure: callers drain pendingOut_ via
//    hasPending()/frontPending()/popPending() before pushing the next packet.
//  - Seek safety: onFlush() keeps the FelShvc instance alive across seeks
//    (required once the hardware decoder enters 2-layer SHVC mode), re-pushes
//    cached VPS/SPS/PPS, and prepends the dual-layer HEVC EOS NAL on the
//    first post-seek unit.
class DvFelSession {
public:
    static constexpr unsigned kMaxStartupPackets = 32;
    static constexpr int kDecoderBuffers = 10;

    enum class State { Probing, Armed, Fallback, Failed };

    struct Config {
        int fpsRate = 0;
        int fpsScale = 0;
        bool webos26 = false;
    };

    explicit DvFelSession(const Config& cfg);
    ~DvFelSession();

    DvFelSession(const DvFelSession&) = delete;
    DvFelSession& operator=(const DvFelSession&) = delete;

    bool hasPending() const { return !pendingOut_.empty(); }
    const Packet& frontPending() const { return pendingOut_.front(); }
    void popPending() {
        if (!pendingOut_.empty()) pendingOut_.pop_front();
    }

    // Consumes one Annex-B video packet. Caller must drain hasPending() first.
    void pushVideo(const Packet& packet, const std::function<bool()>& armFn);

    // Seek/flush: drops pending output, flushes felshvc, re-pushes cached
    // parameter sets, and arms post-seek dual-layer EOS NAL prepend when armed.
    void onFlush();

    // End of stream: drains remaining pictures from felshvc (or flushes
    // startup packets to fallback if EOS arrived while still probing).
    void onDrain();

    State state() const { return state_; }
    const char* stateName() const;
    const std::string& reason() const { return reason_; }
    uint64_t inputPackets() const { return inputPackets_; }
    uint64_t unitsProduced() const { return unitsProduced_; }
    uint64_t enhancedUnits() const { return enhancedUnits_; }
    uint64_t fallbackUnits() const { return fallbackUnits_; }

private:
    void enterFallback(std::string why);
    void drainPulledUnits(int streamIndex, bool prependSeekEosIfNeeded);
    void pushCachedParamSets();

    FelShvc* ctx_ = nullptr;
    State state_ = State::Probing;
    std::string reason_;
    std::vector<Packet> startup_;
    std::deque<Packet> pendingOut_;
    std::vector<uint8_t> cachedParamSets_;
    int lastStreamIndex_ = -1;
    unsigned probingCount_ = 0;
    bool needPostSeekEos_ = false;
    uint64_t inputPackets_ = 0;
    uint64_t unitsProduced_ = 0;
    uint64_t enhancedUnits_ = 0;
    uint64_t fallbackUnits_ = 0;
};

} // namespace player
