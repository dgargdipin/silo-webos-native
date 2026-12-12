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
    contents["codec"]["video"] = spec.videoCodec;
    if (spec.needAudio && !spec.audioCodec.empty()) {
        contents["codec"]["audio"] = spec.audioCodec;
        if (spec.immersiveAtmos) contents["immersive"] = "ATMOS";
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
