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
        } else if (c >= 0xC2 && c <= 0xDF) { // C0/C1 can only be overlong
            len = 2;
        } else if (c >= 0xE0 && c <= 0xEF) {
            len = 3;
        } else if (c >= 0xF0 && c <= 0xF4) { // F5.. can only exceed U+10FFFF
            len = 4;
        }
        const bool truncatedTail = len > 0 && i + len > size;
        bool valid = len > 0 && !truncatedTail;
        uint32_t cp = len == 1 ? c : len == 2 ? (c & 0x1F) : len == 3 ? (c & 0x0F) : (c & 0x07);
        for (size_t k = 1; valid && k < len; ++k) {
            const unsigned char b = static_cast<unsigned char>(data[i + k]);
            if ((b & 0xC0) != 0x80) {
                valid = false;
                break;
            }
            cp = (cp << 6) | (b & 0x3F);
        }
        // Well-formed continuation bytes are not enough: overlong encodings,
        // UTF-16 surrogates and values beyond U+10FFFF are not Unicode scalars.
        if (valid) {
            const uint32_t minCp = len == 1 ? 0 : len == 2 ? 0x80 : len == 3 ? 0x800 : 0x10000;
            const bool surrogate = cp >= 0xD800 && cp <= 0xDFFF;
            if (cp < minCp || surrogate || cp > 0x10FFFF) valid = false;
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

bool recordCallbackErrorIfCurrent(PipelineStats& stats, const EosTracker& eos,
                                  uint64_t callbackContext, const std::string& raw) {
    const std::string msg = sanitizeUtf8(raw, 512);
    if (!eos.acceptsContext(callbackContext)) return false;
    stats.lastError = msg;
    if (stats.firstError.empty()) stats.firstError = msg;
    stats.errors++;
    return true;
}

CallbackDispatch::Actions CallbackDispatch::onEvent(uint64_t callbackContext, CallbackEvent event,
                                                    int rawType, const char* rawName,
                                                    int64_t numValue, const std::string& text,
                                                    int64_t nowMs) {
    Actions actions;
    std::lock_guard<std::mutex> lock(state_.mutex);
    if (!state_.eos.acceptsContext(callbackContext)) {
        state_.stats.staleCallbacks++;
        actions.stale = true;
        return actions;
    }
    {
        // Raw callback trail: names where known, numbers always.
        std::string ev = std::string(rawName) + "(" + std::to_string(rawType) + ") num=" +
                         std::to_string((long long)numValue);
        if (!text.empty()) ev += " str=" + text;
        state_.stats.recentEvents.push_back(std::move(ev));
        while (state_.stats.recentEvents.size() > 40) state_.stats.recentEvents.pop_front();
        PipelineEvent rec;
        rec.seq = ++state_.eventSeq;
        rec.timestampMs = nowMs;
        rec.generation = state_.stats.generation;
        rec.type = rawName;
        rec.numValue = numValue;
        rec.text = text;
        state_.stats.recentEventRecords.push_back(std::move(rec));
        while (state_.stats.recentEventRecords.size() > 40)
            state_.stats.recentEventRecords.pop_front();
    }
    switch (event) {
        case CallbackEvent::FrameReady:
            // Timestamp the callback here, where it arrives: sampling the
            // counter from the frame loop measures observation latency.
            state_.frameGap.observe(nowMs);
            state_.stats.maxCallbackGapMs = state_.frameGap.maxGapMs();
            if (state_.seek.fenced()) {
                state_.stats.lastEvent = "frameReady-fenced";
                state_.stats.fencedFrames++;
            } else {
                state_.stats.presentationPtsNs = numValue;
                state_.stats.hasPresentationPts = true;
                state_.stats.lastEvent = "frameReady";
                state_.stats.frameReady++;
                // A new-segment frame is positive ordering evidence that a
                // fenced EOS callback cannot still arrive.
                state_.eos.quiesceSegment();
                publishEosStats(state_.stats, state_.eos);
            }
            actions.notify = true;
            break;
        case CallbackEvent::LoadCompleted:
            state_.stats.loadCompleted++;
            state_.stats.loaded = true;
            if (state_.stats.playRequests > 0) {
                // A duplicate LOADCOMPLETED before the first Play committed:
                // this generation already reserved its single Play.
                state_.stats.playDuplicates++;
                state_.stats.lastEvent = "loadCompleted-duplicate";
            } else {
                state_.stats.playRequests++;
                state_.stats.playing = false;
                actions.wantPlay = true;
                state_.stats.lastEvent = "loadCompleted";
            }
            actions.notify = true;
            // A duplicate is still the callback that resolves a parked HDR
            // payload (the earlier one may have found no pipeline); only Play
            // is reserved once.
            if (!state_.pendingHdr.empty()) {
                actions.wantHdr = state_.pendingHdr;
                state_.pendingHdr.clear();
            }
            break;
        case CallbackEvent::UnloadCompleted:
            state_.stats.unloadCompleted++;
            state_.stats.loaded = false;
            state_.stats.playing = false;
            // Deliberately keep settled EOS evidence: unload is the normal
            // end of a run and the runner asserts on it. An unsettled request
            // is fenced (not settled) so its late callback cannot settle the
            // next run's request; unload is also the one proof that no
            // callback can remain.
            if (state_.eos.pending() != 0) state_.eos.reset(state_.stats.generation);
            state_.eos.quiesceTeardown();
            publishEosStats(state_.stats, state_.eos);
            state_.stats.lastEvent = "unloadCompleted";
            actions.notify = true;
            break;
        case CallbackEvent::EndOfStream:
            state_.stats.endOfStream++;
            // The firmware event carries no request id: EosTracker settles
            // only the request reserved before the ABI call, exactly once.
            state_.eos.onCallbackFrom(callbackContext);
            publishEosStats(state_.stats, state_.eos);
            state_.stats.lastEvent = "endOfStream";
            actions.notify = true;
            break;
        case CallbackEvent::Playing:
            // The TV can report PLAYING before Play() returns; the Feed gate
            // stays closed until the call itself succeeds. The observation is
            // latched independently: evidence the pipeline reached PLAYING,
            // not that Play() was accepted.
            state_.stats.playingObserved = true;
            if (state_.playOk) {
                state_.stats.playing = true;
                state_.stats.lastEvent = "playing";
            }
            break;
        case CallbackEvent::Paused:
            state_.stats.playing = false;
            state_.stats.lastEvent = "paused";
            break;
        case CallbackEvent::BufferFull:
            state_.stats.bufferFullEvents++;
            state_.stats.lastEvent = "bufferFull";
            break;
        case CallbackEvent::DroppedFrame:
            state_.stats.droppedFrames += (uint64_t)numValue;
            break;
        case CallbackEvent::IntError:
            state_.stats.errors++;
            state_.stats.lastError = "INT_ERROR " + text;
            if (state_.stats.firstError.empty()) state_.stats.firstError = state_.stats.lastError;
            break;
        case CallbackEvent::StrError:
            state_.stats.errors++;
            state_.stats.lastError = "STR_ERROR " + text;
            if (state_.stats.firstError.empty()) state_.stats.firstError = state_.stats.lastError;
            break;
        case CallbackEvent::Other:
            break;
    }
    return actions;
}

bool CallbackDispatch::admitPlay(uint64_t callbackContext) {
    std::lock_guard<std::mutex> lock(state_.mutex);
    if (!state_.eos.acceptsContext(callbackContext)) {
        state_.stats.staleCallbacks++;
        return false;
    }
    // The deferred HDR dispatch of this same LOADCOMPLETED ran first: Pending
    // here means the firmware only stored the payload, Failed that it refused
    // it. Neither may start the pipeline.
    return !hdrSignallingBlocks(state_.stats.hdrState) &&
           !hdrSignallingFailed(state_.stats.hdrState);
}

bool CallbackDispatch::commitPlay(uint64_t callbackContext, bool ok) {
    std::lock_guard<std::mutex> lock(state_.mutex);
    // The callback may have blocked in Play() while a newer Load registered:
    // its result belongs to the retired pipeline and must not overwrite the
    // newer load's readiness.
    if (!state_.eos.acceptsContext(callbackContext)) {
        state_.stats.staleCallbacks++;
        return false;
    }
    state_.playOk = ok;
    state_.playFailed = !ok;
    state_.stats.startupFailed = !ok;
    state_.stats.playAccepted = ok;
    if (ok) {
        state_.stats.playing = true;
        state_.stats.lastEvent = "playing";
    }
    return true;
}

bool CallbackDispatch::commitHdr(uint64_t callbackContext, const std::string& payload,
                                 bool apiPresent, bool ok) {
    std::lock_guard<std::mutex> lock(state_.mutex);
    if (!state_.eos.acceptsContext(callbackContext)) {
        state_.stats.staleCallbacks++;
        return false;
    }
    if (!apiPresent) {
        state_.pendingHdr = payload;
        state_.stats.hdrState = HdrSignalling::Pending;
        state_.stats.lastError = "setHdrInfo failed: api null (deferred)";
        return true;
    }
    state_.stats.hdrInfoSent++;
    if (ok) {
        state_.stats.hdrInfoOk++;
        state_.stats.hdrState = HdrSignalling::Accepted;
        state_.stats.lastEvent = "hdrInfo-ok";
    } else {
        state_.stats.hdrState = HdrSignalling::Failed;
        state_.stats.lastError = "setHdrInfo failed";
    }
    return true;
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
    j["hdrState"] = hdrSignallingName(s.hdrState);
    j["playRequests"] = s.playRequests;
    j["playDuplicates"] = s.playDuplicates;
    j["maxResOk"] = s.maxResOk;
    j["maxResWidth"] = s.maxResWidth;
    j["maxResHeight"] = s.maxResHeight;
    j["maxResFps"] = s.maxResFps;
    // Explicit validity: -1 is not a substitute for an unavailable or
    // legitimately negative media timestamp.
    j["presentationPtsNs"] = s.hasPresentationPts ? json(s.presentationPtsNs) : json(nullptr);
    j["lastFedVideoPtsNs"] = s.hasLastFedVideoPts ? json(s.lastFedVideoPtsNs) : json(nullptr);
    j["lastFedAudioPtsNs"] = s.hasLastFedAudioPts ? json(s.lastFedAudioPtsNs) : json(nullptr);
    j["lastEvent"] = s.lastEvent;
    j["lastError"] = s.lastError;
    j["firstError"] = s.firstError;
    j["loaded"] = s.loaded;
    j["startupFailed"] = s.startupFailed;
    j["playAccepted"] = s.playAccepted;
    j["playingObserved"] = s.playingObserved;
    j["eosSettled"] = s.eosSettled;
    j["eosRearmBlocked"] = s.eosRearmBlocked;
    j["eosHardFenced"] = s.eosHardFenced;
    j["eosRequested"] = s.eosRequested;
    j["eosCompleted"] = s.eosCompleted;
    j["eosPending"] = s.eosPending;
    j["eosPendingGeneration"] = s.eosPendingGeneration;
    j["eosSettledRequest"] = s.eosSettledRequest;
    j["eosSettledGeneration"] = s.eosSettledGeneration;
    j["eosCallbacks"] = s.eosCallbacks;
    j["eosStaleRejected"] = s.eosStaleRejected;
    j["fencedFrames"] = s.fencedFrames;
    j["staleCallbacks"] = s.staleCallbacks;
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
