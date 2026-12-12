#include "player/pipeline_adapter.hpp"

#include <nlohmann/json.hpp>

namespace player {

std::string pipelineStatsJson(const PipelineStats& s) {
    using nlohmann::json;
    json j;
    j["loads"] = s.loads;
    j["unloads"] = s.unloads;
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
    j["startSegmentAccepted"] = s.startSegmentAccepted;
    j["seeksApplied"] = s.seeksApplied;
    j["seekOkCount"] = s.seekOkCount;
    j["hdrInfoSent"] = s.hdrInfoSent;
    j["hdrInfoOk"] = s.hdrInfoOk;
    j["maxResOk"] = s.maxResOk;
    j["maxResWidth"] = s.maxResWidth;
    j["maxResHeight"] = s.maxResHeight;
    j["maxResFps"] = s.maxResFps;
    j["presentationPtsNs"] = s.presentationPtsNs;
    j["lastFedVideoPtsNs"] = s.lastFedVideoPtsNs;
    j["lastFedAudioPtsNs"] = s.lastFedAudioPtsNs;
    j["lastEvent"] = s.lastEvent;
    j["lastError"] = s.lastError;
    j["loaded"] = s.loaded;
    j["startupFailed"] = s.startupFailed;
    j["eosSettled"] = s.eosSettled;
    json events = json::array();
    for (const std::string& e : s.recentEvents) events.push_back(e);
    j["recentEvents"] = std::move(events);
    j["playing"] = s.playing;
    return j.dump();
}

} // namespace player
