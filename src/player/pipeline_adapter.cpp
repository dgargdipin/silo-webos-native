#include "player/pipeline_adapter.hpp"

#include <algorithm>
#include <nlohmann/json.hpp>

namespace player {

std::string sanitizeUtf8(const char* data, size_t size, size_t maxBytes) {
    static constexpr char kReplacement[] = "\xEF\xBF\xBD"; // U+FFFD (3 bytes)
    std::string out;
    if (!data) return out;
    out.reserve(std::min(size, maxBytes));
    size_t i = 0;
    while (i < size) {
        const unsigned char c = static_cast<unsigned char>(data[i]);
        size_t len = 0;
        if (c < 0x80) {
            len = 1;
        } else if ((c & 0xE0) == 0xC0) {
            len = 2;
        } else if ((c & 0xF0) == 0xE0) {
            len = 3;
        } else if ((c & 0xF8) == 0xF0) {
            len = 4;
        }
        const bool truncatedTail = len > 0 && i + len > size;
        bool valid = len > 0 && !truncatedTail;
        for (size_t k = 1; valid && k < len; ++k) {
            if ((static_cast<unsigned char>(data[i + k]) & 0xC0) != 0x80) valid = false;
        }
        const size_t outLen = valid ? len : sizeof(kReplacement) - 1;
        // Truncate on a boundary: never emit half a sequence or half U+FFFD.
        if (out.size() + outLen > maxBytes) break;
        if (valid) {
            out.append(data + i, len);
            i += len;
        } else {
            out.append(kReplacement, sizeof(kReplacement) - 1);
            if (truncatedTail) break; // one replacement for a cut tail
            i += 1; // resynchronize on the next byte
        }
    }
    return out;
}

std::string pipelineStatsJson(const PipelineStats& s) {
    using nlohmann::json;
    json j;
    j["loads"] = s.loads;
    j["unloads"] = s.unloads;
    j["generation"] = s.generation;
    j["loadCompleted"] = s.loadCompleted;
    j["unloadCompleted"] = s.unloadCompleted;
    j["endOfStream"] = s.endOfStream;
    j["frameReady"] = s.frameReady;
    j["bufferFullEvents"] = s.bufferFullEvents;
    j["droppedFrames"] = s.droppedFrames;
    j["errors"] = s.errors;
    j["feedOk"] = s.feedOk;
    j["feedBufferFull"] = s.feedBufferFull;
    j["feedErrors"] = s.feedErrors;
    j["fedVideoPackets"] = s.fedVideoPackets;
    j["fedAudioPackets"] = s.fedAudioPackets;
    j["fedVideoBytes"] = s.fedVideoBytes;
    j["fedAudioBytes"] = s.fedAudioBytes;
    j["startSegmentAccepted"] = s.startSegmentAccepted;
    j["seeksApplied"] = s.seeksApplied;
    j["seekOkCount"] = s.seekOkCount;
    j["hdrInfoSent"] = s.hdrInfoSent;
    j["hdrInfoOk"] = s.hdrInfoOk;
    j["maxResOk"] = s.maxResOk;
    j["maxResWidth"] = s.maxResWidth;
    j["maxResHeight"] = s.maxResHeight;
    j["maxResFps"] = s.maxResFps;
    // Explicit validity: -1 is not a substitute for an unavailable or
    // legitimately negative media timestamp.
    j["presentationPtsNs"] = s.hasPresentationPts ? json(s.presentationPtsNs) : json(nullptr);
    j["lastFedVideoPtsNs"] = s.lastFedVideoPtsNs;
    j["lastFedAudioPtsNs"] = s.lastFedAudioPtsNs;
    j["lastEvent"] = s.lastEvent;
    j["lastError"] = s.lastError;
    j["firstError"] = s.firstError;
    j["loaded"] = s.loaded;
    j["startupFailed"] = s.startupFailed;
    j["playAccepted"] = s.playAccepted;
    j["playingObserved"] = s.playingObserved;
    j["eosSettled"] = s.eosSettled;
    j["eosRearmBlocked"] = s.eosRearmBlocked;
    j["eosRequested"] = s.eosRequested;
    j["eosCompleted"] = s.eosCompleted;
    json events = json::array();
    for (const std::string& e : s.recentEvents) events.push_back(e);
    j["recentEvents"] = std::move(events);
    json records = json::array();
    for (const PipelineEvent& e : s.recentEventRecords) {
        records.push_back({{"seq", e.seq},
                           {"timestampMs", e.timestampMs},
                           {"generation", e.generation},
                           {"type", e.type},
                           {"numValue", e.numValue},
                           {"text", e.text}});
    }
    j["recentEventRecords"] = std::move(records);
    j["playing"] = s.playing;
    // Callback text is untrusted: replace invalid UTF-8 instead of throwing
    // on the frame thread (a truncated firmware string must not kill playback).
    return j.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

} // namespace player
