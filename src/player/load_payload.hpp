#pragma once

#include <cstdint>
#include <string>

#include "player/artifact_hash.hpp"
#include "player/packet_queue.hpp"

namespace player {

// Subset of the Kodi Load payload (docs/kodi-reference.md §1) needed by
// the BUFFERSTREAM adapter. Field spelling follows the wire protocol
// exactly, including Kodi's "seperatedPTS".
struct LoadSpec {
    std::string appId = "dev.ether.silowebos.native";
    std::string windowId; // exported Wayland foreign window id ("" = none yet)
    std::string videoCodec; // pipeline name, e.g. "H264", "HEVC"
    std::string audioCodec; // pipeline name, e.g. "AAC", "EAC3" ("" if none)
    bool needAudio = true;
    int width = 0;
    int height = 0;
    int fpsRate = 0;
    int fpsScale = 0;
    int64_t ptsToDecodeNs = 0;
    bool immersiveAtmos = false;
    // Kodi codec-specific audio options merged into `contents` (e.g.
    // {"dtsInfo":{"channels":6,"frequency":48}}); empty = none.
    std::string audioOptJson;
    int maxWidth = 0; // >0 => option.adaptiveStreaming caps (Kodi :710-716;
    int maxHeight = 0; //  filled by adapter from smp::util::getMaxVideoResolution)
    int maxFrameRate = 0;
    int dolbyProfile = 0; // >0 => contents.DolbyHdrInfo (Kodi @ eb23114 :622)
    bool dolbyDualTrack = false;
    bool dolbyEncrypted = false;
};

std::string buildLoadPayload(const LoadSpec& spec);
std::string buildFeedPayload(const Packet& packet);
std::string buildSetTimeToDecodePayload(int64_t ptsNs);
// Kodi SetupAudio codec-specific options for the EFFECTIVE wire codec (not
// the source): a software AC3 output must not retain AAC/DTS source options,
// and DTS profile variants (DTSX/DTSE) keep dtsInfo. Empty when the wire
// codec needs no options. aacProfile is FFmpeg's profile (Kodi sends +1) and
// hasExtradata selects raw over ADTS AAC framing.
std::string audioOptInfoJson(const std::string& wireCodec, int channels,
                             int sampleRate, int aacProfile, bool hasExtradata);
// Pipeline codec name for an FFmpeg codec name ("h264" -> "H264", ...).
// Returns "" for unsupported codecs.
std::string pipelineCodecName(const std::string& ffmpegCodecName);
// Audio codec preference rank for stream selection (higher wins).
// Adapted from Kodi StreamUtils::GetCodecPriority (GPL-2.0-or-later,
// xbmc/utils/StreamUtils.cpp @ eb23114; see docs/kodi-reference.md).
int audioCodecPriority(const std::string& ffmpegCodecName);

// One audio route: the single demuxed audio stream that is active, the
// codec the file carries, and the codec the pipeline is told to decode.
// Load, late attach, switching and software output all consume this.
struct AudioRoute {
    int streamIndex = -1;        // demuxer stream index (-1 = no audio)
    std::string sourceCodec;     // FFmpeg codec name ("aac", "dts", ...)
    std::string wireCodec;       // pipeline codec name; "" = not attached yet
    std::string optInfoJson;     // Kodi codec-specific options
    bool softwareOutput = false; // true when Silo transcodes before feeding
    bool attached() const { return streamIndex >= 0 && !wireCodec.empty(); }
};

// Build the route for one demuxed stream. softwareWireCodec is the codec the
// software transcoder emits ("" = passthrough of the source codec).
AudioRoute makeAudioRoute(int streamIndex, const std::string& ffmpegCodecName,
                          const std::string& optInfoJson = {},
                          const std::string& softwareWireCodec = {});
// "" when the route is playable; otherwise why it is rejected.
std::string audioRouteError(const AudioRoute& route);
// Feed invariant: true only for an audio packet from the route's stream
// while the route is attached.
bool packetBelongsToAudioRoute(const AudioRoute& route, const Packet& packet);

// /state.run identity fields as one JSON object: id plus, per artifact,
// <name>Sha256 (observed on device), <name>Sha256Staged and <name>Sha256Match
// (true/false, or null when either side is unavailable -- never a guessed
// match). Unavailable strings are published as null.
std::string runIdentityJson(const RunIdentity& identity);
// Parse a staged identity descriptor (spike.identity.json). False when the
// text is not a JSON object; a missing, null or malformed field stays empty
// (unavailable) instead of becoming an untrusted value.
bool parseRunIdentity(const std::string& text, RunIdentity& out);

} // namespace player
