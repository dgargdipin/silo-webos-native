#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "player/packet_queue.hpp"

namespace player {

// AVCC -> Annex-B conversion for H.264/HEVC elementary packets via
// FFmpeg's mp4toannexb bitstream filters (the Starfish RAW feed expects
// Annex-B; Kodi does the same conversion in CBitstreamConverter).
// Compiled only with SILO_HAVE_FFMPEG; inert otherwise.
class AnnexBConverter {
public:
    AnnexBConverter();
    ~AnnexBConverter();
    AnnexBConverter(const AnnexBConverter&) = delete;
    AnnexBConverter& operator=(const AnnexBConverter&) = delete;

    // codecName: FFmpeg name ("h264"/"hevc"). Returns false for other
    // codecs (caller feeds packets unconverted).
    bool open(const std::string& codecName, const std::vector<uint8_t>& extradata);
    bool active() const { return bsf_ != nullptr; }

    // Converts one packet; output keeps input timestamps/flags, data is
    // the Annex-B bytes (all bsf output packets concatenated).
    bool convert(const Packet& in, Packet& out);
    // Drop bsf state (call on seek/flush); reopens with stored params.
    bool reset();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    void* bsf_ = nullptr; // AVBSFContext* (opaque here)
    std::string codec_;
    std::vector<uint8_t> extradata_;
};

} // namespace player
