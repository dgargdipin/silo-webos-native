#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "player/packet_queue.hpp"

namespace player {

// Audio transcode fallback (decode -> swr resample -> AC3 encode), used
// when the pipeline cannot take the source codec (Kodi transcodes to AC3
// within the same Load, declaring "AC3" as contents.codec.audio).
// Compiled only with SILO_HAVE_FFMPEG; inert otherwise.
class AudioTranscoder {
public:
    AudioTranscoder();
    ~AudioTranscoder();
    AudioTranscoder(const AudioTranscoder&) = delete;
    AudioTranscoder& operator=(const AudioTranscoder&) = delete;

    // sourceCodecName: FFmpeg decoder name ("dts", "truehd", "aac", ...).
    // Target is always native AC3 at a valid AC3 sample rate (32/44.1/48 kHz)
    // and matching channel count.
    bool open(const std::string& sourceCodecName, int sampleRate, int channels,
              const std::vector<uint8_t>& extradata = {});
    bool active() const;
    // Clears buffered PCM backlog and flushes decoder/encoder on seek.
    void reset();

    // Transcodes one source packet into zero+ AC3 packets (same PTS
    // clock, rescaled). Output packets carry kind=Audio.
    bool transcode(const Packet& in, std::vector<Packet>& out);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace player
