#include "player/load_payload.hpp"

#include <cstdio>

#include <nlohmann/json.hpp>

namespace player {
namespace {

std::string hexPointer(const void* p) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%#lx", (unsigned long)(uintptr_t)p);
    return buf;
}

} // namespace

std::string pipelineCodecName(const std::string& ffmpegCodecName) {
    if (ffmpegCodecName == "h264") return "H264";
    if (ffmpegCodecName == "hevc") return "H265";
    if (ffmpegCodecName == "vp9") return "VP9";
    if (ffmpegCodecName == "vp8") return "VP8";
    if (ffmpegCodecName == "av1") return "AV1";
    if (ffmpegCodecName == "aac") return "AAC";
    if (ffmpegCodecName == "ac3") return "AC3";
    if (ffmpegCodecName == "eac3") return "AC3 PLUS";
    if (ffmpegCodecName == "ac4") return "AC4";
    if (ffmpegCodecName == "mp3") return "MP3";
    if (ffmpegCodecName == "opus") return "OPUS";
    if (ffmpegCodecName == "dts") return "DTS";
    return "";
}

// Adapted from Kodi StreamUtils::GetCodecPriority (GPL-2.0-or-later,
// xbmc/utils/StreamUtils.cpp @ eb23114). Lossless formats rank above
// lossy passthrough codecs; unknown codecs rank 0.
int audioCodecPriority(const std::string& ffmpegCodecName) {
    if (ffmpegCodecName == "truehd_atmos") return 11;
    if (ffmpegCodecName == "dtshd_ma_x_imax") return 10;
    if (ffmpegCodecName == "dtshd_ma_x") return 9;
    if (ffmpegCodecName == "flac") return 8;
    if (ffmpegCodecName == "truehd") return 7;
    if (ffmpegCodecName == "dtshd_ma") return 6;
    if (ffmpegCodecName == "dtshd_hra") return 5;
    if (ffmpegCodecName == "eac3_ddp_atmos") return 4;
    if (ffmpegCodecName == "eac3") return 3;
    if (ffmpegCodecName == "dts") return 2;
    if (ffmpegCodecName == "ac3") return 1;
    return 0;
}

std::string buildLoadPayload(const LoadSpec& spec) {
    using nlohmann::json;
    json contents;
    contents["format"] = "RAW";
    contents["provider"] = spec.appId;
    contents["esInfo"]["pauseAtDecodeTime"] = true;
    contents["esInfo"]["seperatedPTS"] = true;
    contents["esInfo"]["ptsToDecode"] = spec.ptsToDecodeNs;
    contents["esInfo"]["videoWidth"] = spec.width;
    contents["esInfo"]["videoHeight"] = spec.height;
    if (spec.fpsRate > 0 && spec.fpsScale > 0) {
        contents["esInfo"]["videoFpsValue"] = spec.fpsRate;
        contents["esInfo"]["videoFpsScale"] = spec.fpsScale;
    }
    if (spec.dolbyProfile > 0) {
        contents["DolbyHdrInfo"]["encryptionType"] = spec.dolbyEncrypted ? "all" : "clear";
        contents["DolbyHdrInfo"]["profileId"] = spec.dolbyProfile;
        contents["DolbyHdrInfo"]["trackType"] = spec.dolbyDualTrack ? "dual" : "single";
    }
    contents["codec"]["video"] = spec.videoCodec;
    if (spec.needAudio && !spec.audioCodec.empty()) {
        contents["codec"]["audio"] = spec.audioCodec;
        if (spec.immersiveAtmos) contents["immersive"] = "ATMOS";
        if (!spec.audioOptJson.empty()) {
            // Kodi passes the same object as optInfo (SetupAudio): options
            // such as dtsInfo/ac3PlusInfo/aacInfo ride next to esInfo.
            const json opt = json::parse(spec.audioOptJson, nullptr, false);
            if (opt.is_object())
                for (auto it = opt.begin(); it != opt.end(); ++it) contents[it.key()] = it.value();
        }
    }

    json payload;
    payload["mediaTransportType"] = "BUFFERSTREAM";
    payload["option"]["appId"] = spec.appId;
    payload["option"]["needAudio"] = spec.needAudio && !spec.audioCodec.empty();
    if (!spec.windowId.empty()) payload["option"]["windowId"] = spec.windowId;
    payload["option"]["transmission"]["contentsType"] = "LIVE";
    payload["option"]["transmission"]["trickType"] = "client-side";
    payload["option"]["seekMode"] = "keep-rate";
    payload["option"]["useDroppedFrameEvent"] = true;
    payload["option"]["externalStreamingInfo"]["contents"] = contents;
    // Kodi Load parity (MediaPipelineWebOS.cpp @ eb23114 :683-716):
    // streamQualityInfo flags + bufferingCtrInfo (0/1MB/2MB/8MB constants
    // :78-85) + per-codec adaptiveStreaming caps from the firmware query.
    // VP9/AV1 produced zero frames without this block (H264 unaffected).
    auto& esi = payload["option"]["externalStreamingInfo"];
    esi["streamQualityInfo"] = true;
    esi["streamQualityInfoNonFlushable"] = true;
    esi["streamQualityInfoCorruptedFrame"] = true;
    esi["bufferingCtrInfo"]["preBufferByte"] = 0;
    esi["bufferingCtrInfo"]["bufferMinLevel"] = 0;
    esi["bufferingCtrInfo"]["bufferMaxLevel"] = 0;
    esi["bufferingCtrInfo"]["qBufferLevelVideo"] = 0;
    esi["bufferingCtrInfo"]["srcBufferLevelVideo"]["minimum"] = 1 * 1024 * 1024;
    esi["bufferingCtrInfo"]["srcBufferLevelVideo"]["maximum"] = 8 * 1024 * 1024;
    esi["bufferingCtrInfo"]["qBufferLevelAudio"] = 0;
    esi["bufferingCtrInfo"]["srcBufferLevelAudio"]["minimum"] = 1 * 1024 * 1024;
    esi["bufferingCtrInfo"]["srcBufferLevelAudio"]["maximum"] = 2 * 1024 * 1024;
    if (spec.maxWidth > 0 && spec.maxHeight > 0 && spec.maxFrameRate > 0) {
        payload["option"]["adaptiveStreaming"]["adaptiveResolution"] = true;
        payload["option"]["adaptiveStreaming"]["maxWidth"] = spec.maxWidth;
        payload["option"]["adaptiveStreaming"]["maxHeight"] = spec.maxHeight;
        payload["option"]["adaptiveStreaming"]["maxFrameRate"] = spec.maxFrameRate;
    }
    // Kodi wraps the descriptor: {"args": [<payload>]} — the TV library
    // throws "No such node (args)" (observed on-device SIGABRT) without it.
    json wrapped;
    wrapped["args"] = json::array({payload});
    return wrapped.dump();
}

std::string buildFeedPayload(const Packet& packet) {
    using nlohmann::json;
    json payload;
    payload["bufferAddr"] = hexPointer(packet.data ? packet.data->data() : nullptr);
    payload["bufferSize"] = packet.size();
    payload["pts"] = packet.feedPtsNs();
    payload["esData"] = static_cast<int>(packet.kind);
    return payload.dump();
}

std::string buildSetTimeToDecodePayload(int64_t ptsNs) {
    using nlohmann::json;
    json payload;
    payload["position"] = ptsNs;
    return payload.dump();
}

} // namespace player
