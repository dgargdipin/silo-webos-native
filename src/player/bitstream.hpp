#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "player/packet_queue.hpp"

namespace player {

// Removes HDR10+ SEI messages (user_data_registered_itu_t_t35,
// payloadType 4, country 0xB5 / provider 0x003C / code 0x0001) from an
// HEVC Annex-B access unit. Adapted from Kodi CBitstreamConverter
// SetRemoveHdr10Plus (GPL-2.0-or-later, xbmc/cores/VideoPlayer/
// VideoPlayer|BitstreamConverter @ eb23114), which enables it because the
// webOS pipeline ignores HDR10+. Stripping is a quality demotion, so it is
// opt-in only: normal playback preserves HDR10+.
// Pure (no FFmpeg): returns input unchanged when no HDR10+ SEI present.
std::string stripHevcHdr10PlusSei(const std::string& annexb);

// Removes Dolby Vision RPU (NAL 62) and EL (NAL 63) from an HEVC Annex-B
// access unit. Only for an explicit DV-off/base-layer route: P5 and P10.0
// have no compatible base layer and must not use this.
std::string stripHevcDolbyVisionNals(const std::string& annexb);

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
    // Applied to HEVC output in convert() (DV-off fallback only).
    void setStripDolbyVision(bool on) { stripDv_ = on; }
    // Applied to HEVC output in convert(). Off by default: HDR10+ is
    // preserved unless a caller explicitly trades it away.
    void setStripHdr10Plus(bool on) { stripHdr10_ = on; }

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
    bool stripDv_ = false;
    bool stripHdr10_ = false;
    std::vector<uint8_t> extradata_;
};

} // namespace player
