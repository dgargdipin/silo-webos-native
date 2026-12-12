// Starfish BUFFERSTREAM adapter (TARGET_WEBOS only). Implements the
// Kodi-proven feed contract from docs/kodi-reference.md §§1-5 without
// copying Kodi code: Load a descriptor (never a URL), feed elementary
// packets by hex pointer + PTS, pipeline owns the presentation clock.
#ifdef TARGET_WEBOS

#include "player/pipeline_adapter.hpp"

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>

#include <starfish-media-pipeline/StarfishMediaAPIs.h>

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
    // escape into the app: convert to recorded errors.
    template <typename F>
    bool guarded(F&& fn, const char* what) {
        try {
            return fn();
        } catch (const std::exception& e) {
            std::lock_guard<std::recursive_mutex> lock(mutex_);
            stats_.lastError = std::string(what) + " threw: " + e.what();
            stats_.errors++;
            std::fprintf(stderr, "silo-player: %s threw: %s\n", what, e.what());
            return false;
        } catch (...) {
            std::lock_guard<std::recursive_mutex> lock(mutex_);
            stats_.lastError = std::string(what) + " threw unknown exception";
            stats_.errors++;
            std::fprintf(stderr, "silo-player: %s threw unknown exception\n", what);
            return false;
        }
    }

    bool load(const LoadSpec& spec, std::string& error) override {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (api_) {
            // Fresh adapter per Load (Kodi recreates the object on
            // stream reopen paths); drop the previous one first.
            api_.reset();
        }
        api_ = std::make_unique<StarfishMediaAPIs>();
        bool notifyOk = false;
        guarded([&] { notifyOk = api_->notifyForeground(); return notifyOk; }, "notifyForeground");
        if (!notifyOk) {
            stats_.lastError = "notifyForeground failed";
            std::fprintf(stderr, "silo-player: notifyForeground failed\n");
        }
        const std::string payload = buildLoadPayload(spec);
        auto trampoline = [](int type, int64_t numValue, const char* strValue, void* data) {
            static_cast<StarfishPipeline*>(data)->onEvent(type, numValue, strValue);
        };
        bool loadOk = false;
        guarded([&] { loadOk = api_->Load(payload.c_str(), trampoline, this); return loadOk; }, "Load");
        if (!loadOk) {
            error = "Starfish Load failed (payload follows in log)";
            stats_.lastError = error;
            stats_.errors++;
            std::fprintf(stderr, "silo-player: Load payload: %s\n", payload.c_str());
            api_.reset();
            return false;
        }
        stats_.loads++;
        stats_.lastEvent = "load-sent";
        return true;
    }

    FeedResult feed(const Packet& packet) override {
        std::unique_ptr<StarfishMediaAPIs> api;
        {
            std::lock_guard<std::recursive_mutex> lock(mutex_);
            if (!api_) {
                stats_.feedErrors++;
                stats_.lastError = "feed before load";
                return FeedResult::Error;
            }
            // Hold a local copy of the pointer's pointee validity: the
            // Packet's shared bytes outlive this call by contract.
            const std::string payload = buildFeedPayload(packet);
            std::string result;
            guarded([&] { result = api_->Feed(payload.c_str()); return true; }, "Feed");
            if (result.find("BufferFull") != std::string::npos) {
                stats_.feedBufferFull++;
                stats_.lastEvent = "feed-buffer-full";
                return FeedResult::BufferFull;
            }
            if (result.find("Ok") != std::string::npos) {
                stats_.feedOk++;
                if (packet.kind == StreamKind::Video) stats_.fedVideoPackets++;
                if (packet.kind == StreamKind::Audio) stats_.fedAudioPackets++;
                return FeedResult::Ok;
            }
            stats_.feedErrors++;
            stats_.lastError = "feed result: " + result;
            std::fprintf(stderr, "silo-player: Feed error result=%s kind=%d pts=%lld\n",
                         result.c_str(), (int)packet.kind, (long long)packet.feedPtsNs());
            return FeedResult::Error;
        }
    }

    bool unload(int timeoutMs, std::string& error) override {
        uint64_t before;
        {
            std::lock_guard<std::recursive_mutex> lock(mutex_);
            if (!api_) return true;
            before = stats_.unloadCompleted;
            bool unloadOk = false;
            guarded([&] { unloadOk = api_->Unload(); return unloadOk; }, "Unload");
            if (!unloadOk) {
                error = "Starfish Unload failed";
                stats_.lastError = error;
                return false;
            }
            stats_.unloads++;
        }
        std::unique_lock<std::recursive_mutex> lock(mutex_);
        const bool done = cv_.wait_for(lock, std::chrono::milliseconds(timeoutMs),
                                       [&] { return stats_.unloadCompleted > before; });
        if (!done) {
            error = "timeout waiting for UNLOADCOMPLETED";
            stats_.lastError = error;
        }
        return done;
    }

    bool flush() override {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (!api_) return false;
        bool ok = false;
        guarded([&] { ok = api_->flush(); return ok; }, "flush");
        if (!ok) stats_.lastError = "flush failed";
        return ok;
    }

    bool play() override {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (!api_) return false;
        bool ok = false;
        guarded([&] { ok = api_->Play(); return ok; }, "Play");
        return ok;
    }

    bool pause() override {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (!api_) return false;
        bool ok = false;
        guarded([&] { ok = api_->Pause(); return ok; }, "Pause");
        return ok;
    }

    bool pushEos() override {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (!api_) return false;
        bool ok = false;
        guarded([&] { ok = api_->pushEOS(); return ok; }, "pushEOS");
        return ok;
    }

    PipelineStats stats() const override {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        return stats_;
    }

private:
    void onEvent(int type, int64_t numValue, const char* strValue) {
        const std::string str = strValue ? strValue : "";
        bool notify = false;
        {
            std::lock_guard<std::recursive_mutex> lock(mutex_);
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
                    // Kodi calls Play() from this callback (contract §2).
                    if (api_ && !api_->Play()) {
                        stats_.lastError = "Play from LOADCOMPLETED failed";
                        stats_.errors++;
                    }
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
        if (notify) cv_.notify_all();
    }

    mutable std::recursive_mutex mutex_; // recursive: Feed may re-enter via callback on same thread
    std::condition_variable_any cv_; // any-mutex: works with recursive_mutex
    PipelineStats stats_;
    std::unique_ptr<StarfishMediaAPIs> api_;
};

} // namespace

std::unique_ptr<PipelineAdapter> makeStarfishPipeline() {
    return std::make_unique<StarfishPipeline>();
}

} // namespace player

#endif // TARGET_WEBOS
