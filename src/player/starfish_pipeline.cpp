// Starfish BUFFERSTREAM adapter (TARGET_WEBOS only). Implements the
// Kodi-proven feed contract from docs/kodi-reference.md §§1-5 without
// copying Kodi code: Load a descriptor (never a URL), feed elementary
// packets by hex pointer + PTS, pipeline owns the presentation clock.
//
// Locking discipline (learned on-device): mutex_ guards stats_ ONLY.
// No Starfish ABI call is ever made while holding it — callbacks arrive
// on pipeline threads and must never block behind a call that is itself
// waiting for the pipeline (observed wedge: Unload under lock).
#ifdef TARGET_WEBOS

#include "player/pipeline_adapter.hpp"

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>

#include <dlfcn.h>

#include <starfish-media-pipeline/StarfishMediaAPIs.h>
#include <player-factory/custompipeline.hpp>
#include <player-factory/customplayer.hpp>

namespace player {
namespace {

class StarfishPipeline final : public PipelineAdapter {
public:
    ~StarfishPipeline() override {
        if (api_) {
            std::string err;
            unload(300, err);
            api_.reset();
        }
    }

    // The TV libraries throw C++ exceptions across the ABI (observed:
    // std::out_of_range "No such node (args)" -> SIGABRT). Never let one
    // escape into the app: convert to recorded errors. Callable WITHOUT
    // mutex_ held; records under lock on failure.
    template <typename F>
    bool guarded(F&& fn, const char* what) {
        try {
            return fn();
        } catch (const std::exception& e) {
            recordError(std::string(what) + " threw: " + e.what());
            std::fprintf(stderr, "silo-player: %s threw: %s\n", what, e.what());
            return false;
        } catch (...) {
            recordError(std::string(what) + " threw unknown exception");
            std::fprintf(stderr, "silo-player: %s threw unknown exception\n", what);
            return false;
        }
    }

    void recordError(const std::string& msg) {
        std::lock_guard<std::mutex> lock(mutex_);
        stats_.lastError = msg;
        stats_.errors++;
    }

    bool load(const LoadSpec& spec, std::string& error) override {
        api_.reset();
        api_ = std::make_unique<StarfishMediaAPIs>();
        StarfishMediaAPIs* api = api_.get();
        bool notifyOk = false;
        guarded([&] { notifyOk = api->notifyForeground(); return notifyOk; }, "notifyForeground");
        if (!notifyOk) std::fprintf(stderr, "silo-player: notifyForeground failed\n");
        const std::string payload = buildLoadPayload(spec);
        auto trampoline = [](int type, int64_t numValue, const char* strValue, void* data) {
            static_cast<StarfishPipeline*>(data)->onEvent(type, numValue, strValue);
        };
        bool loadOk = false;
        guarded([&] { loadOk = api->Load(payload.c_str(), trampoline, this); return loadOk; }, "Load");
        if (!loadOk) {
            error = "Starfish Load failed (payload follows in log)";
            recordError(error);
            std::fprintf(stderr, "silo-player: Load payload: %s\n", payload.c_str());
            api_.reset();
            return false;
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stats_.loads++;
            stats_.lastEvent = "load-sent";
        }
        return true;
    }

    FeedResult feed(const Packet& packet) override {
        StarfishMediaAPIs* api = api_.get();
        if (!api) {
            recordError("feed before load");
            std::lock_guard<std::mutex> lock(mutex_);
            stats_.feedErrors++;
            return FeedResult::Error;
        }
        if (packet.kind == StreamKind::Video && pendingSeek_) {
            pendingSeek_ = false;
            applySeekSequence(api, packet.feedPtsNs());
        }
        const std::string payload = buildFeedPayload(packet);
        std::string result;
        guarded([&] { result = api->Feed(payload.c_str()); return true; }, "Feed");
        if (result.find("BufferFull") != std::string::npos) {
            std::lock_guard<std::mutex> lock(mutex_);
            stats_.feedBufferFull++;
            stats_.lastEvent = "feed-buffer-full";
            return FeedResult::BufferFull;
        }
        if (result.find("Ok") != std::string::npos) {
            std::lock_guard<std::mutex> lock(mutex_);
            stats_.feedOk++;
            if (packet.kind == StreamKind::Video) stats_.fedVideoPackets++;
            if (packet.kind == StreamKind::Audio) stats_.fedAudioPackets++;
            return FeedResult::Ok;
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stats_.feedErrors++;
            stats_.lastError = "feed result: " + result;
        }
        std::fprintf(stderr, "silo-player: Feed error result=%s kind=%d pts=%lld\n",
                     result.c_str(), (int)packet.kind, (long long)packet.feedPtsNs());
        return FeedResult::Error;
    }

    bool unload(int timeoutMs, std::string& error) override {
        StarfishMediaAPIs* api = api_.get();
        if (!api) return true;
        uint64_t before;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            before = stats_.unloadCompleted;
        }
        bool ok = false;
        guarded([&] { ok = api->Unload(); return ok; }, "Unload");
        if (!ok) {
            error = "Starfish Unload failed";
            recordError(error);
            return false;
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stats_.unloads++;
        }
        std::unique_lock<std::mutex> lock(mutex_);
        const bool done = cv_.wait_for(lock, std::chrono::milliseconds(timeoutMs),
                                       [&] { return stats_.unloadCompleted > before; });
        if (!done) {
            error = "timeout waiting for UNLOADCOMPLETED";
            // stats_ already locked by wait lock; set directly.
            stats_.lastError = error;
        }
        return done;
    }

    bool flush() override {
        StarfishMediaAPIs* api = api_.get();
        if (!api) return false;
        bool ok = false;
        guarded([&] { ok = api->flush(); return ok; }, "flush");
        if (!ok) recordError("flush failed");
        return ok;
    }

    bool play() override {
        StarfishMediaAPIs* api = api_.get();
        if (!api) return false;
        bool ok = false;
        guarded([&] { ok = api->Play(); return ok; }, "Play");
        return ok;
    }

    bool pause() override {
        StarfishMediaAPIs* api = api_.get();
        if (!api) return false;
        bool ok = false;
        guarded([&] { ok = api->Pause(); return ok; }, "Pause");
        return ok;
    }

    bool pushEos() override {
        StarfishMediaAPIs* api = api_.get();
        if (!api) return false;
        bool ok = false;
        guarded([&] { ok = api->pushEOS(); return ok; }, "pushEOS");
        return ok;
    }

    bool changeAudioCodec(const std::string& codecName, const std::string& optInfoJson) override {
        StarfishMediaAPIs* api = api_.get();
        if (!api) return false;
        using Fn = bool (StarfishMediaAPIs::*)(const std::string&, const std::string&);
        static Fn fn = [] {
            void* p = dlsym(RTLD_DEFAULT,
                "_ZN17StarfishMediaAPIs16changeAudioCodecERKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEES7_");
            Fn f = nullptr;
            if (p) std::memcpy(&f, &p, sizeof(f)); // member-ptr cast via storage
            return f;
        }();
        if (!fn) {
            recordError("changeAudioCodec symbol missing on this firmware");
            return false;
        }
        bool ok = false;
        guarded([&] { ok = (api->*fn)(codecName, optInfoJson); return ok; }, "changeAudioCodec");
        return ok;
    }

    bool setTimeToDecode(int64_t ptsNs) override {
        StarfishMediaAPIs* api = api_.get();
        if (!api) return false;
        const std::string payload = buildSetTimeToDecodePayload(ptsNs);
        bool ok = false;
        guarded([&] { ok = api->setTimeToDecode(payload.c_str()); return ok; }, "setTimeToDecode");
        return ok;
    }

    bool sendSegmentEvent() override {
        StarfishMediaAPIs* api = api_.get();
        if (!api || !api->player) return false;
        bool ok = false;
        guarded([&] {
            auto* player = static_cast<mediapipeline::CustomPlayer*>(api->player.get());
            auto* pipeline = static_cast<mediapipeline::CustomPipeline*>(player->getPipeline().get());
            if (!pipeline) return false;
            pipeline->sendSegmentEvent();
            return true;
        }, "sendSegmentEvent");
        if (!ok) recordError("sendSegmentEvent failed");
        return ok;
    }

    void armSeek() override { pendingSeek_ = true; }

    PipelineStats stats() const override {
        std::lock_guard<std::mutex> lock(mutex_);
        return stats_;
    }

private:
    // Kodi order (contract §3): setTimeToDecode(packetPts) -> <11
    // fallback setContentInfo -> sendSegmentEvent, all before feeding
    // the first post-flush video packet.
    void applySeekSequence(StarfishMediaAPIs* api, int64_t ptsNs) {
        bool ttd = setTimeToDecode(ptsNs);
        if (!ttd) {
            bool fb = false;
            fb = guarded([&] {
                auto* player = static_cast<mediapipeline::CustomPlayer*>(api->player.get());
                auto* pipeline = static_cast<mediapipeline::CustomPipeline*>(player->getPipeline().get());
                if (!pipeline) return false;
                MEDIA_CUSTOM_CONTENT_INFO_T info{};
                pipeline->loadSpi_getInfo(&info);
                info.ptsToDecode = ptsNs;
                pipeline->setContentInfo(MEDIA_CUSTOM_SRC_TYPE_ES, &info);
                return true;
            }, "setContentInfoFallback");
            ttd = fb;
        }
        const bool seg = sendSegmentEvent();
        std::lock_guard<std::mutex> lock(mutex_);
        stats_.seeksApplied++;
        if (ttd && seg) stats_.seekOkCount++;
        stats_.lastEvent = "seek-applied";
    }

    void onEvent(int type, int64_t numValue, const char* strValue) {
        const std::string str = strValue ? strValue : "";
        bool notify = false;
        bool wantPlay = false;
        StarfishMediaAPIs* api = api_.get();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            switch (type) {
                case PF_EVENT_TYPE_FRAMEREADY:
                    stats_.presentationPtsNs = numValue;
                    stats_.frameReady++;
                    stats_.lastEvent = "frameReady";
                    notify = true;
                    break;
                case PF_EVENT_TYPE_STR_STATE_UPDATE__LOADCOMPLETED:
                    stats_.loadCompleted++;
                    stats_.loaded = true;
                    stats_.playing = true;
                    stats_.lastEvent = "loadCompleted";
                    notify = true;
                    wantPlay = true; // Kodi calls Play() from this callback
                    break;
                case PF_EVENT_TYPE_STR_STATE_UPDATE__UNLOADCOMPLETED:
                    stats_.unloadCompleted++;
                    stats_.loaded = false;
                    stats_.playing = false;
                    stats_.lastEvent = "unloadCompleted";
                    notify = true;
                    break;
                case PF_EVENT_TYPE_STR_STATE_UPDATE__PLAYING:
                    stats_.playing = true;
                    stats_.lastEvent = "playing";
                    break;
                case PF_EVENT_TYPE_STR_STATE_UPDATE__PAUSED:
                    stats_.playing = false;
                    stats_.lastEvent = "paused";
                    break;
                case PF_EVENT_TYPE_STR_BUFFERFULL:
                    stats_.bufferFullEvents++;
                    stats_.lastEvent = "bufferFull";
                    break;
                case PF_EVENT_TYPE_DROPPED_FRAME:
                    stats_.droppedFrames += (uint64_t)numValue;
                    break;
                case PF_EVENT_TYPE_INT_ERROR:
                    stats_.errors++;
                    stats_.lastError = "INT_ERROR " + str;
                    std::fprintf(stderr, "silo-player: INT_ERROR num=%lld str=%s\n",
                                 (long long)numValue, str.c_str());
                    break;
                case PF_EVENT_TYPE_STR_ERROR:
                    stats_.errors++;
                    stats_.lastError = "STR_ERROR " + str;
                    std::fprintf(stderr, "silo-player: STR_ERROR num=%lld str=%s\n",
                                 (long long)numValue, str.c_str());
                    break;
                default:
                    break;
            }
        }
        if (wantPlay && api) {
            bool ok = false;
            guarded([&] { ok = api->Play(); return ok; }, "Play");
            if (!ok) recordError("Play from LOADCOMPLETED failed");
        }
        if (notify) cv_.notify_all();
    }

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    PipelineStats stats_;
    std::unique_ptr<StarfishMediaAPIs> api_;
    bool pendingSeek_ = false; // main-thread only (feed path)
};

} // namespace

std::unique_ptr<PipelineAdapter> makeStarfishPipeline() {
    return std::make_unique<StarfishPipeline>();
}

} // namespace player

#endif // TARGET_WEBOS
