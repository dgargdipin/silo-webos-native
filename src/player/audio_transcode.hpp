#pragma once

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

    // sourceCodecName: FFmpeg decoder name ("dts", "truehd", ...).
    // Target is always native AC3 at the source rate/channels (capped
    // to encoder-supported layouts at first frame).
    bool open(const std::string& sourceCodecName, int sampleRate, int channels);
    bool active() const;

    // Transcodes one source packet into zero+ AC3 packets (same PTS
    // clock, rescaled). Output packets carry kind=Audio.
    bool transcode(const Packet& in, std::vector<Packet>& out);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace player
