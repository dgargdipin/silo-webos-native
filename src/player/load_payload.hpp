#pragma once

#include <cstdint>
#include <string>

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
// Pipeline codec name for an FFmpeg codec name ("h264" -> "H264", ...).
// Returns "" for unsupported codecs.
std::string pipelineCodecName(const std::string& ffmpegCodecName);
// Audio codec preference rank for stream selection (higher wins).
// Adapted from Kodi StreamUtils::GetCodecPriority (GPL-2.0-or-later,
// xbmc/utils/StreamUtils.cpp @ eb23114; see docs/kodi-reference.md).
int audioCodecPriority(const std::string& ffmpegCodecName);

} // namespace player
