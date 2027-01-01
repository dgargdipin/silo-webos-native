#include "player/load_payload.hpp"
#include "player/earc_audio_webos.hpp"

#include <algorithm>
#include <cctype>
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
// lossy passthrough codecs. Kodi's table omits ALAC and PCM, whose former
// rank 0 put a lossless default track BELOW an AC-3 compatibility track; both
// now share the DTS-HD MA tier, above every lossy entry. Still-unknown codecs
// stay 0: nothing here claims they are lossless.
int audioCodecPriority(const std::string& ffmpegCodecName) {
    if (ffmpegCodecName == "truehd_atmos") return 11;
    if (ffmpegCodecName == "dtshd_ma_x_imax") return 10;
    if (ffmpegCodecName == "dtshd_ma_x") return 9;
    if (ffmpegCodecName == "flac") return 8;
    if (ffmpegCodecName == "truehd" || ffmpegCodecName == "mlp") return 7;
    if (ffmpegCodecName == "alac") return 6;
    if (ffmpegCodecName.rfind("pcm_", 0) == 0) return 6;
    if (ffmpegCodecName == "dtshd_ma") return 6;
    if (ffmpegCodecName == "dtshd_hra") return 5;
    if (ffmpegCodecName == "eac3_ddp_atmos") return 4;
    if (ffmpegCodecName == "eac3") return 3;
    if (ffmpegCodecName == "dts") return 2;
    if (ffmpegCodecName == "ac3") return 1;
    return 0;
}

AudioRoute makeAudioRoute(int streamIndex, const std::string& ffmpegCodecName,
                          const std::string& optInfoJson, const std::string& softwareWireCodec) {
    AudioRoute route;
    route.streamIndex = streamIndex;
    route.sourceCodec = ffmpegCodecName;
    route.wireCodec = softwareWireCodec.empty() ? pipelineCodecName(ffmpegCodecName) : softwareWireCodec;
    route.optInfoJson = optInfoJson;
    route.softwareOutput = !softwareWireCodec.empty();
    return route;
}

std::string audioRouteError(const AudioRoute& route) {
    if (route.streamIndex < 0) {
        if (!route.wireCodec.empty() || route.softwareOutput)
            return "output declared without a source stream";
        return {}; // no audio at all is a valid route
    }
    if (route.sourceCodec.empty()) return "stream has no source codec";
    if (route.softwareOutput) {
        // AudioTranscoder encodes AC3 only (audio_transcode.hpp).
        if (route.wireCodec != "AC3") return "software output must be AC3";
        return {};
    }
    if (route.earcBypass) {
        if (route.sourceCodec == "truehd" && route.wireCodec == "TRUEHD_EARC") return {};
        return "unsupported eARC bypass audio route: " + route.sourceCodec;
    }
    const std::string native = pipelineCodecName(route.sourceCodec);
    if (native.empty()) return "unsupported audio codec: " + route.sourceCodec;
    if (!route.wireCodec.empty()) {
        // DTSX/DTSE are Kodi's profile-driven DTS wire names.
        const bool dtsVariant = route.sourceCodec == "dts" &&
                                (route.wireCodec == "DTSX" || route.wireCodec == "DTSE");
        if (route.wireCodec != native && !dtsVariant)
            return "wire codec " + route.wireCodec + " does not match source " + route.sourceCodec;
    }
    return {};
}

bool packetBelongsToAudioRoute(const AudioRoute& route, const Packet& packet) {
    if (packet.kind != StreamKind::Audio) return false;
    return route.attached() && packet.streamIndex == route.streamIndex;
}

namespace {

// FFmpeg libavcodec/defs.h DTS and E-AC3 profile values (ABI constants,
// repeated here so load_payload.hpp never pulls FFmpeg into host/UI builds).
constexpr int kDtsProfileEs = 30;
constexpr int kDtsProfileHdHra = 50;
constexpr int kDtsProfileHdMa = 60;
constexpr int kDtsProfileHdMaX = 61;
constexpr int kDtsProfileHdMaXImax = 62;
constexpr int kEac3ProfileDdpAtmos = 30;
constexpr int kTrueHdProfileAtmos = 30;

bool titleMentionsAtmos(const std::string& title) {
    if (title.empty()) return false;
    std::string lower = title;
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return lower.find("atmos") != std::string::npos;
}

bool isTrueHdAtmosStream(const StreamInfo& stream) {
    return stream.codecName == "truehd" &&
           (stream.profile == kTrueHdProfileAtmos || titleMentionsAtmos(stream.title));
}

bool isSoftwareTranscodeAudioCodec(const std::string& codecName) {
    return codecName == "flac" || codecName == "alac" || codecName == "vorbis" ||
           codecName.rfind("pcm_", 0) == 0;
}

// Kodi ranks profiles, not codec names: DTS-HD MA and DTS:X are demuxed as
// plain "dts", so the demuxed name alone would rank them as core DTS.
std::string rankName(const StreamInfo& stream) {
    if (stream.codecName == "truehd") {
        if (earcTrueHdAvailable()) return isTrueHdAtmosStream(stream) ? "truehd_atmos" : "truehd";
#if defined(SILO_HAVE_FFMPEG) && defined(SILO_HAVE_SWRESAMPLE)
        // Software fallback decodes TrueHD -> 640 kbps AC3 5.1 (no Atmos height
        // metadata), so rank alongside AC3: native DD+ Atmos / EAC3 / DTS win
        // automatically when eARC is unavailable, while TrueHD default tracks
        // and TrueHD-only remuxes still play immediately without blocking.
        return "ac3";
#else
        return isTrueHdAtmosStream(stream) ? "truehd_atmos" : "truehd";
#endif
    }
#if defined(SILO_HAVE_FFMPEG) && defined(SILO_HAVE_SWRESAMPLE)
    if (isSoftwareTranscodeAudioCodec(stream.codecName)) {
        // Software fallback decodes FLAC/ALAC/Vorbis/PCM -> AC3 (448 kbps 2.0 /
        // 640 kbps 5.1): native surround tracks (DD+ Atmos/EAC3/DTS) still win
        // when present, while FLAC/PCM beats AAC and plays seamlessly.
        return "ac3";
    }
#endif
    if (stream.codecName == "eac3" && stream.profile == kEac3ProfileDdpAtmos)
        return "eac3_ddp_atmos";
    if (stream.codecName != "dts") return stream.codecName;
    switch (stream.profile) {
        case kDtsProfileHdMaXImax: return "dtshd_ma_x_imax";
        case kDtsProfileHdMaX: return "dtshd_ma_x";
        case kDtsProfileHdMa: return "dtshd_ma";
        case kDtsProfileHdHra: return "dtshd_hra";
        default: return "dts";
    }
}

// Kodi's DTS wire names (MediaPipelineWebOS.cpp @ eb23114 :940-948): only the
// profiles with their own Starfish name get one; DTS-HD MA/HRA stay "DTS",
// the family name the pipeline accepts.
std::string nativeWireCodec(const StreamInfo& stream) {
    if (stream.codecName != "dts") return pipelineCodecName(stream.codecName);
    if (stream.profile == kDtsProfileHdMaX || stream.profile == kDtsProfileHdMaXImax)
        return "DTSX";
    if (stream.profile == kDtsProfileEs) return "DTSE";
    return "DTS";
}

} // namespace

int audioStreamPriority(const StreamInfo& stream) {
    return audioCodecPriority(rankName(stream));
}

AudioRouteResult buildNativeAudioRoute(const StreamInfo& stream) {
    AudioRouteResult result;
    // Identity is recorded even when refused, so a refusal names its track.
    result.route.streamIndex = stream.index;
    result.route.sourceCodec = stream.codecName;
    if (stream.kind != StreamKind::Audio) {
        result.reason = "stream is not audio";
        return result;
    }
    if (stream.index < 0) {
        result.reason = "stream has no index";
        return result;
    }
    if (stream.codecName.empty()) {
        result.reason = "stream has no source codec";
        return result;
    }
    if (stream.codecName == "truehd") {
        if (stream.channels <= 0 || stream.sampleRate <= 0) {
            result.reason = "audio stream reports no channels or frequency";
            return result;
        }
        if (earcTrueHdAvailable()) {
            result.route.streamIndex = stream.index;
            result.route.sourceCodec = stream.codecName;
            result.route.wireCodec = "TRUEHD_EARC";
            result.route.earcBypass = true;
            result.route.immersiveAtmos = isTrueHdAtmosStream(stream);
            result.reason = audioRouteError(result.route);
            result.supported = result.reason.empty();
            return result;
        }
#if defined(SILO_HAVE_FFMPEG) && defined(SILO_HAVE_SWRESAMPLE)
        // Fast software fallback (TrueHD -> 640 kbps AC3 5.1 via AudioTranscoder)
        // when eARC + Pass Through + receiver TrueHD support is not active.
        const int outRate =
            (stream.sampleRate == 32000 || stream.sampleRate == 44100 || stream.sampleRate == 48000)
                ? stream.sampleRate
                : 48000;
        const int outChannels = stream.channels >= 6 ? 6 : (stream.channels > 0 ? stream.channels : 2);
        result.route = makeAudioRoute(stream.index, stream.codecName,
                                      audioOptInfoJson("AC3", outChannels, outRate, -1, false),
                                      "AC3");
        result.route.immersiveAtmos = false;
        result.reason = audioRouteError(result.route);
        result.supported = result.reason.empty();
        return result;
#else
        result.reason = earcTrueHdUnavailableReason();
        return result;
#endif
    }
#if defined(SILO_HAVE_FFMPEG) && defined(SILO_HAVE_SWRESAMPLE)
    if (isSoftwareTranscodeAudioCodec(stream.codecName)) {
        if (stream.channels <= 0 || stream.sampleRate <= 0) {
            result.reason = "audio stream reports no channels or frequency";
            return result;
        }
        const int outRate =
            (stream.sampleRate == 32000 || stream.sampleRate == 44100 || stream.sampleRate == 48000)
                ? stream.sampleRate
                : 48000;
        const int outChannels =
            stream.channels >= 6 ? 6 : (stream.channels > 0 ? stream.channels : 2);
        result.route = makeAudioRoute(stream.index, stream.codecName,
                                      audioOptInfoJson("AC3", outChannels, outRate, -1, false),
                                      "AC3");
        result.route.immersiveAtmos = false;
        result.reason = audioRouteError(result.route);
        result.supported = result.reason.empty();
        return result;
    }
#endif
    const std::string wire = nativeWireCodec(stream);
    if (wire.empty()) {
        // No conversion happens here; another original track is the only
        // alternative to this one.
        result.reason = "no Starfish codec for audio codec: " + stream.codecName;
        return result;
    }
    if (stream.channels <= 0 || stream.sampleRate <= 0) {
        // Kodi's options would otherwise declare channels/frequency 0.
        result.reason = "audio stream reports no channels or frequency";
        return result;
    }
    // MediaIoWorker wraps raw AAC frames in standard 7-byte ADTS headers so
    // LG Starfish always receives self-describing ADTS frames (MKV/MP4 raw
    // frames without AudioSpecificConfig produce silent output otherwise).
    const bool adtsWrapped = (wire == "AAC");
    result.route = makeAudioRoute(stream.index, stream.codecName,
                                  audioOptInfoJson(wire, stream.channels, stream.sampleRate,
                                                   stream.profile,
                                                   adtsWrapped ? false : !stream.extradata.empty()));
    result.route.wireCodec = wire; // makeAudioRoute knows the source, not the profile
    result.route.immersiveAtmos =
        (stream.codecName == "eac3" && stream.profile == kEac3ProfileDdpAtmos);
    result.reason = audioRouteError(result.route);
    result.supported = result.reason.empty();
    return result;
}

namespace {

// A declared hash is exactly 64 hex digits, lowercased; anything else is no
// identity at all. Same rule the runner applies to what it stages.
std::string normalizedSha256(const std::string& value) {
    if (value.size() != 64) return {};
    std::string out = value;
    for (char& c : out) {
        const bool digit = c >= '0' && c <= '9';
        const bool lower = c >= 'a' && c <= 'f';
        const bool upper = c >= 'A' && c <= 'F';
        if (!digit && !lower && !upper) return {};
        if (upper) c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

} // namespace

std::string runIdentityJson(const RunIdentity& identity) {
    using nlohmann::json;
    json out;
    out["id"] = identity.runId.empty() ? json(nullptr) : json(identity.runId);
    const auto pair = [&out](const char* name, const std::string& observed,
                             const std::string& staged) {
        const std::string key = name;
        out[key] = observed.empty() ? json(nullptr) : json(observed);
        out[key + "Staged"] = staged.empty() ? json(nullptr) : json(staged);
        switch (compareArtifactIdentity(observed, staged)) {
            case ArtifactIdentity::Match: out[key + "Match"] = true; break;
            case ArtifactIdentity::Mismatch: out[key + "Match"] = false; break;
            case ArtifactIdentity::Unavailable: out[key + "Match"] = nullptr; break;
        }
    };
    pair("binarySha256", identity.binarySha256, identity.binaryStagedSha256);
    pair("fixtureSha256", identity.fixtureSha256, identity.fixtureStagedSha256);
    return out.dump();
}

bool parseRunIdentity(const std::string& text, RunIdentity& out) {
    using nlohmann::json;
    const json parsed = json::parse(text, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object()) return false;
    out = RunIdentity{};
    const auto str = [&parsed](const char* key) -> std::string {
        const auto it = parsed.find(key);
        return it != parsed.end() && it->is_string() ? it->get<std::string>() : std::string();
    };
    out.runId = str("runId");
    out.binaryStagedSha256 = normalizedSha256(str("binarySha256"));
    out.fixtureStagedSha256 = normalizedSha256(str("fixtureSha256"));
    return true;
}

std::string audioOptInfoJson(const std::string& wireCodec, int channels,
                             int sampleRate, int aacProfile, bool hasExtradata) {
    using nlohmann::json;
    json opt;
    if (wireCodec == "AAC") {
        opt["aacInfo"] = {{"channels", channels},
                          {"format", hasExtradata ? "raw" : "adts"},
                          {"frequency", sampleRate / 1000.0}};
        if (aacProfile >= 0 && aacProfile < 255) opt["aacInfo"]["profile"] = aacProfile + 1;
    } else if (wireCodec == "AC3" || wireCodec == "AC3 PLUS") {
        opt["ac3PlusInfo"] = {{"channels", channels}, {"frequency", sampleRate / 1000.0}};
    } else if (wireCodec == "DTS" || wireCodec == "DTSX" || wireCodec == "DTSE") {
        opt["dtsInfo"] = {{"channels", channels}, {"frequency", sampleRate / 1000.0}};
    }
    return opt.empty() ? std::string() : opt.dump();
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
    const bool starfishAudio = spec.needAudio && !spec.earcBypass && !spec.audioCodec.empty();
    if (starfishAudio) {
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
    payload["option"]["needAudio"] = starfishAudio;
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

std::string buildHdrInfoPayload(const HdrMetadata& hdr) {
    using nlohmann::json;
    const std::string hdrType = hdr.colorTransfer == 16 ? "HDR10"
                                : hdr.colorTransfer == 18 ? "HLG"
                                                          : "none";
    json sei;
    if (hdr.hasMasteringPrimaries) {
        // FFmpeg stores the primaries in gbr order; the wire order is the
        // display order (Kodi sends it the same way).
        sei["displayPrimariesX0"] = hdr.primX[1];
        sei["displayPrimariesY0"] = hdr.primY[1];
        sei["displayPrimariesX1"] = hdr.primX[2];
        sei["displayPrimariesY1"] = hdr.primY[2];
        sei["displayPrimariesX2"] = hdr.primX[0];
        sei["displayPrimariesY2"] = hdr.primY[0];
        sei["whitePointX"] = hdr.whiteX;
        sei["whitePointY"] = hdr.whiteY;
    }
    if (hdr.hasMasteringLuminance) {
        sei["minDisplayMasteringLuminance"] = hdr.minLuminanceX10000;
        sei["maxDisplayMasteringLuminance"] = hdr.maxLuminanceX10000;
    }
    if (hdr.hasContentLight) {
        sei["maxContentLightLevel"] = hdr.maxCLL;
        sei["maxPicAverageLightLevel"] = hdr.maxFALL;
    }
    if (sei.empty() && hdrType == "none") return {};
    json out;
    if (hdr.colorTransfer != 2) out["hdrType"] = hdrType;
    // The VUI fields ride along whether or not static mastering SEI exists:
    // they are separate observations of the same stream, and dropping them
    // left an HLG declaration with no primaries, matrix or range at all. A
    // field the demuxer did not report stays out instead of asserting a
    // default: FFmpeg's AVCOL_PRI/TRC/SPC_UNSPECIFIED is 2 and
    // AVCOL_RANGE_UNSPECIFIED is 0 (a full range is AVCOL_RANGE_JPEG = 2).
    json vui;
    if (hdr.colorTransfer != 2) vui["transferCharacteristics"] = hdr.colorTransfer;
    if (hdr.colorPrimaries != 2) vui["colorPrimaries"] = hdr.colorPrimaries;
    if (hdr.colorSpace != 2) vui["matrixCoeffs"] = hdr.colorSpace;
    if (hdr.colorRange != 0) vui["videoFullRangeFlag"] = hdr.colorRange == 2;
    if (!sei.empty()) out["sei"] = sei;
    if (!vui.empty()) out["vui"] = vui;
    return out.dump();
}

bool hdrMetadataObserved(const HdrMetadata& hdr) {
    return hdr.colorTransfer != 2 || hdr.colorPrimaries != 2 || hdr.colorSpace != 2 ||
           hdr.colorRange != 0 || hdr.hasMasteringPrimaries || hdr.hasMasteringLuminance ||
           hdr.hasContentLight || hdr.dvCompatibilityId >= 0;
}

} // namespace player
