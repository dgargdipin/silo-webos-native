#pragma once

#include <cstdint>
#include <string>

#include "player/artifact_hash.hpp"
#include "player/demuxer.hpp"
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
    bool earcBypass = false; // Starfish runs video-only; LG audiosink handles eARC MAT/bitstream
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
    bool dolbyElPresent = false;
    bool dolbyEncrypted = false;
    // The route's required setHdrInfo() declaration, when it has one. It is
    // carried by the Load transaction so the adapter can establish Pending
    // BEFORE the Load ABI call: a synchronous LOADCOMPLETED can arrive from
    // inside Load(), and Play must not be admitted before the adapter knows
    // signalling is required. Not part of the Load payload.
    std::string hdrInfoJson;
};

std::string buildLoadPayload(const LoadSpec& spec);
std::string buildFeedPayload(const Packet& packet);
std::string buildSetTimeToDecodePayload(int64_t ptsNs);

// HDR/DV metadata observed on the demuxed video stream. Only fields the
// container or decoder actually reported are set: a default is "unobserved",
// never an inferred SDR declaration.
struct HdrMetadata {
    int colorPrimaries = 2; // AVCOL_PRI_UNSPECIFIED
    int colorTransfer = 2;  // AVCOL_TRC_UNSPECIFIED (16 = PQ, 18 = HLG)
    int colorSpace = 2;     // AVCOL_SPC_UNSPECIFIED
    int colorRange = 0;     // AVCOL_RANGE_UNSPECIFIED (2 = JPEG/full)
    // Mastering display (CTA-861.3) and content light, pre-scaled like the
    // demuxer/Kodi SEI payload (primaries x50000, luminance x10000).
    bool hasMasteringPrimaries = false;
    bool hasMasteringLuminance = false;
    int primX[3] = {0, 0, 0};
    int primY[3] = {0, 0, 0};
    int whiteX = 0, whiteY = 0;
    int minLuminanceX10000 = 0, maxLuminanceX10000 = 0;
    bool hasContentLight = false;
    int maxCLL = 0, maxFALL = 0;
    // Dolby Vision configuration: compatibility id < 0 means no parsed
    // record (a bare dvhe/dvh1 tag is refused before this is ever used).
    int dvCompatibilityId = -1;
    bool dvBlPresent = false;
    bool dvElPresent = false;
    bool dvRpuPresent = false;
};

// Kodi setHdrInfo payload (MediaPipelineWebOS.cpp @ eb23114): the declared
// hdrType plus every SEI/VUI field the stream actually carries. Each field is
// independent: an HLG stream with no static mastering SEI still declares its
// primaries, matrix and range. A field the demuxer did not report is omitted
// (unknown, never a guess). Empty when the stream declares neither an HDR
// transfer nor mastering metadata: there is then nothing to tell the pipeline.
std::string buildHdrInfoPayload(const HdrMetadata& hdr);
// Did the source report any colour/HDR fact at all? The defaults mean
// "unobserved", so this is the one answer to "does the route carry source
// metadata": it is not the same observation as a declaration being built,
// submitted or accepted.
bool hdrMetadataObserved(const HdrMetadata& hdr);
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
    bool earcBypass = false;     // true when audio routes via LG eARC audiosink bypass
    bool immersiveAtmos = false; // true for observed E-AC3 / TrueHD Dolby Atmos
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

// A demuxed stream's qualified route, or the reason there is none. An
// unsupported result is never a hint to substitute another track or a lossy
// conversion: the original track either plays as-is or is refused.
struct AudioRouteResult {
    AudioRoute route;
    bool supported = false;
    std::string reason; // "" exactly when supported
};

// The single audio-route builder: initial selection, switching and the Load
// payload all take their wire codec and codec options from here. DTS keeps
// its profile-driven wire name (DTSX/DTSE) plus dtsInfo; a codec Starfish has
// no name for is refused.
AudioRouteResult buildNativeAudioRoute(const StreamInfo& stream);
// Priority rank of one demuxed audio stream (higher wins). Profile-aware:
// DTS-HD MA/DTS:X arrive as plain "dts", and the Kodi table ranks profiles.
int audioStreamPriority(const StreamInfo& stream);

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
