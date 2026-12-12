#include <chrono>
#include <filesystem>
#include <cstring>
#include <fstream>
#include <algorithm>
#include <memory>
#include <deque>
#include <mutex>
#include <iostream>
#include <string>

#include "version.hpp"

#ifdef SILO_HAVE_FFMPEG
#define __STDC_CONSTANT_MACROS // FFmpeg headers require this in C++ (Kodi patch 002)
extern "C" { // FFmpeg 8 headers carry no extern "C" guards (Kodi wraps likewise)
#include <libavutil/avutil.h>
#include <libavformat/avformat.h>
#include <libavcodec/defs.h>
}
#endif

#ifdef SILO_HAVE_LIBASS
extern "C" {
#include <ass/ass.h>
}
#endif

#ifdef TARGET_WEBOS
#include <cstdlib>

#include <atomic>
#include <thread>

#include <luna-service2/lunaservice.h>
#include <nlohmann/json.hpp>

#include "platform/debug_server.hpp"
#include "platform/surface.hpp"
#ifdef SILO_HAVE_FFMPEG
#include "player/bitstream.hpp"
#include "player/demuxer.hpp"
#include "player/load_payload.hpp"
#include "player/audio_transcode.hpp"
#include "player/packet_queue.hpp"
#include "player/pipeline_adapter.hpp"
#include "player/subtitle_decoder.hpp"
#endif
#endif

#ifdef TARGET_WEBOS
namespace {
// Kodi SetupAudio (:850-947) codec-specific options for one stream.
std::string audioOptInfo(const player::StreamInfo& a) {
    using nlohmann::json;
    json opt;
    if (a.codecName == "aac") {
        opt["aacInfo"] = {{"channels", a.channels},
                          {"profile", a.profile + 1},
                          {"format", a.extradata.empty() ? "adts" : "raw"},
                          {"frequency", a.sampleRate / 1000.0}};
    } else if (a.codecName == "eac3" || a.codecName == "ac3") {
        opt["ac3PlusInfo"] = {{"channels", a.channels}, {"frequency", a.sampleRate / 1000.0}};
    } else if (a.codecName == "dts") {
        opt["dtsInfo"] = {{"channels", a.channels}, {"frequency", a.sampleRate / 1000.0}};
    }
    return opt.empty() ? std::string() : opt.dump();
}

// The single active audio track: codecs we can name first, then Kodi's
// priority; demux order breaks ties. A file whose only audio is unnameable
// still selects it so the route check rejects it explicitly.
int selectInitialAudioStream(const player::Demuxer& demux) {
    int best = -1;
    int bestRank = -1;
    for (const auto& st : demux.streams()) {
        if (st.kind != player::StreamKind::Audio) continue;
        const bool named = !player::pipelineCodecName(st.codecName).empty();
        const int rank = (named ? 100 : 0) + player::audioCodecPriority(st.codecName);
        if (rank > bestRank) { best = st.index; bestRank = rank; }
    }
    return best;
}

const player::StreamInfo* audioStreamAt(const player::Demuxer& demux, int index) {
    if (index < 0) return nullptr;
    for (const auto& st : demux.streams())
        if (st.kind == player::StreamKind::Audio && st.index == index) return &st;
    return nullptr;
}

// Route for a stream that is (re)attached to a running pipeline.
player::AudioRoute attachAudioRoute(const player::StreamInfo& a) {
    return player::makeAudioRoute(a.index, a.codecName, audioOptInfo(a));
}
} // namespace
#endif

int main() {
    std::cout << "silo " << silo::version() << std::endl;
#ifdef SILO_HAVE_FFMPEG
    std::cout << av_version_info() << std::endl;
    std::cout << "avformat " << avformat_version() << std::endl;
#endif
#ifdef SILO_HAVE_LIBASS
    std::cout << "libass " << ass_library_version() << std::endl;
#endif

#ifdef TARGET_WEBOS
    std::string text = "silo ";
    text += silo::version();
#ifdef SILO_HAVE_FFMPEG
    {
        std::string info = av_version_info();
        std::string token = info.substr(0, info.find_first_of(" \n"));
        text += " ffmpeg ";
        text += token;
        text += " avformat ";
        text += std::to_string(avformat_version());
    }
#endif
#ifdef SILO_HAVE_LIBASS
    text += " libass ";
    text += std::to_string(ass_library_version());
#endif
    platform::Surface surface;
    if (!surface.init(text)) {
        std::cerr << "silo: surface init failed" << std::endl;
        return 1;
    }

    const char* dirEnv = std::getenv("SILO_DEBUG_DIR");
    const std::string appDir = (dirEnv && *dirEnv)
                                   ? dirEnv
                                   : "/media/developer/apps/usr/palm/applications/dev.ether.silowebos.native";

    // M1 spike mode: active only when spike.enabled + fixture.mkv sit
    // next to the binary in the app dir (packaged for on-TV spikes;
    // absent in normal hello runs). Single-threaded feeder in the
    // frame loop: demux -> bounded queues -> Starfish Feed, retaining
    // the head packet on BufferFull (contract §1/Codex ruling).
    struct ConfigState {
        std::atomic<int> platformCode{-1};
        std::atomic<bool> supportHDR{false};
        std::mutex m;
        std::string edidType;
    };
    struct Spike {
        bool active = false;
        int stage = 0; // 0 wait-export, 1 feed, 2 drain, 3 done, 4 failed
        player::Demuxer demux;
        player::AnnexBConverter converter;
        player::AudioTranscoder transcoder;
        player::PacketQueue videoQ, audioQ;
        std::unique_ptr<player::PipelineAdapter> pipe;
        std::string error;
        uint64_t subtitlePackets = 0;
        // Subs mode: first subtitle stream -> SubtitleDecoder -> libass
        // track (text) or bitmapCues -> overlay (bitmap codecs).
        player::SubtitleDecoder subDec;
        int subStreamIndex = -1;
        bool subIsBitmap = false;
        int videoW = 1920, videoH = 1080;
        struct BitmapCue {
            std::vector<uint8_t> rgba;
            int x = 0, y = 0, w = 0, h = 0;
            int64_t startMs = 0, endMs = 0;
        };
        std::vector<BitmapCue> bitmapCues;
        std::string mode = "retain"; // spike.mode file: retain|overwrite|pressure
        uint64_t bufferFullRetries = 0;
        uint64_t overwritten = 0;
        bool eosSent = false;
        // Monotonic stage/drain deadlines (no synthetic +=16 timers).
        std::chrono::steady_clock::time_point stageAt = std::chrono::steady_clock::now();
        std::chrono::steady_clock::time_point eosRequestedAt;
        uint64_t eosBefore = 0; // ENDOFSTREAM count when EOS was requested
        int nextWaitMs = 16;    // scheduler wake deadline for the UI dispatch
        player::FeedScheduler sched;
        // libass cue state (spike 3; guarded by cueMutex for /state reads)
        void* assLib = nullptr;
        void* assRen = nullptr;
        void* assTrack = nullptr;
        std::mutex cueMutex;
        bool cueVisible = false;
        int cueX = 0, cueY = 0, cueW = 0, cueH = 0;
        int64_t lastCuePtsNs = -1;
        // Spike 4: Luna config capture (shared with detached thread) + switch state.
        std::shared_ptr<ConfigState> cfgState = std::make_shared<ConfigState>();
        std::atomic<bool> switched{false};
        std::atomic<int> activeAudio{-1};
        int switchAttempts = 0;
        std::atomic<bool> seek2Done{false};
        std::atomic<bool> seekDone{false};
        std::atomic<bool> seekOk{false};
        uint64_t framesAtSeek = 0;
        std::atomic<bool> switchOk{false};
        std::atomic<bool> lateAudioOk{false};
        int lateAudioAttempts = 0;
        player::Packet pendingPkt;   // queue-rejected packet, retried next loop
        bool hasPendingPkt = false;
        int videoIndex = -1;         // only this video track is fed
        bool dvOff = false;          // spike.dvoff: explicit base-layer route
        std::deque<player::Packet> pendingTranscoded; // rejected transcode suffix
        int eosAttempts = 0;
        int audioIndex = -1;        // only this audio track is read/fed
        player::AudioRoute audioRoute;
        int secondAudioIndex = -1;  // switch-mode target
        std::atomic<bool> hdrApplied{false};
        int64_t seekLogTargetNs = -1; // main-thread: log first post-seek video pkt
        int videoTransfer = -1;
    } spike;
#ifdef SILO_HAVE_FFMPEG
    {
        std::error_code ec;
        // Range mode (M1 task 12): spike.mode=range + spike.url ->
        // openUrl (libcurl range AVIO) instead of fixture.mkv; the
        // fixture file need not exist in that mode.
        std::string rangeUrl;
        {
            std::ifstream modeFile(appDir + "/spike.mode");
            std::string m;
            if (modeFile && std::getline(modeFile, m)) {
                while (!m.empty() && (m.back() == '\r' || m.back() == '\n' || m.back() == ' ')) m.pop_back();
                if (m == "overwrite" || m == "pressure" || m == "switch" || m == "seek" || m == "hdr" || m == "range" || m == "subs" || m == "transcode" || m == "vfirst" || m == "noaudio" || m == "declonly" || m == "lateaudio") spike.mode = m;
            }
            if (spike.mode == "range") {
                std::ifstream urlFile(appDir + "/spike.url");
                if (urlFile && std::getline(urlFile, rangeUrl)) {
                    while (!rangeUrl.empty() && (rangeUrl.back() == '\r' || rangeUrl.back() == '\n' || rangeUrl.back() == ' ')) rangeUrl.pop_back();
                }
            }
        }
        const bool enabled = std::filesystem::exists(appDir + "/spike.enabled", ec) &&
                             (std::filesystem::exists(appDir + "/fixture.mkv", ec) ||
                              (spike.mode == "range" && !rangeUrl.empty()));
        if (enabled) {
            std::string err;
            const bool opened = spike.mode == "range"
                                    ? spike.demux.openUrl(rangeUrl, err)
                                    : spike.demux.open(appDir + "/fixture.mkv", err);
            if (opened) {
                // One initial audio track: filter every other audio stream
                // at the demuxer so a mixed-track file cannot contaminate
                // the single audio queue (an explicit switch flips it).
                spike.audioIndex = selectInitialAudioStream(spike.demux);
                if (spike.audioIndex >= 0) spike.demux.selectAudioStream(spike.audioIndex);
                if (const auto* v = spike.demux.findStream(player::StreamKind::Video)) {
                    spike.videoTransfer = v->colorTransfer;
                    if (v->width > 0) spike.videoW = v->width;
                    if (v->height > 0) spike.videoH = v->height;
                    const bool conv = spike.converter.open(v->codecName, v->extradata);
                    {
                        std::error_code dec;
                        spike.dvOff = std::filesystem::exists(appDir + "/spike.dvoff", dec);
                        spike.converter.setStripDolbyVision(spike.dvOff);
                        if (spike.dvOff)
                            std::cout << "silo: DV off requested (base-layer route when compatible)" << std::endl;
                    }
                    std::cout << "silo: annexb converter " << (conv ? "on" : "off") << " for " << v->codecName << std::endl;
                }
                // Subs mode: select first subtitle stream and open its
                // decoder. Text codecs feed a libass track created below;
                // bitmap codecs feed bitmapCues -> overlay. The spike.ass
                // file-track fallback runs only when no subtitle stream
                // was selected/opened.
                const player::StreamInfo* subStreamPtr = nullptr;
                bool subsStream = false;
                if (spike.mode == "subs") {
                    subStreamPtr = spike.demux.findStream(player::StreamKind::Subtitle);
                    if (subStreamPtr) {
                        spike.subStreamIndex = subStreamPtr->index;
                        std::string derr;
                        subsStream = spike.subDec.open(*subStreamPtr, derr);
                        spike.subIsBitmap = subsStream && spike.subDec.isBitmapCodec();
                        std::cout << "silo: subs stream idx=" << subStreamPtr->index
                                  << " codec=" << subStreamPtr->codecName
                                  << " decoder=" << subsStream << " bitmap=" << spike.subIsBitmap
                                  << (subsStream ? "" : (" err=" + derr)) << std::endl;
                    } else {
                        std::cout << "silo: subs mode but no subtitle stream; file-track fallback" << std::endl;
                    }
                }
#ifdef SILO_HAVE_LIBASS
                if (subsStream && !spike.subIsBitmap) {
                    auto* lib = ass_library_init();
                    if (lib) {
                        auto* ren = ass_renderer_init(lib);
                        if (ren) {
                            {
                                std::ifstream fontFile(appDir + "/DejaVuSans.ttf", std::ios::binary);
                                std::string fontData((std::istreambuf_iterator<char>(fontFile)), std::istreambuf_iterator<char>());
                                if (!fontData.empty())
                                    ass_add_font(lib, "DejaVu Sans", fontData.data(), (int)fontData.size());
                            }
                            ass_set_frame_size(ren, 1920, 1080);
                            ass_set_fonts(ren, nullptr, "sans-serif", 0, nullptr, 0);
                            auto* track = ass_new_track(lib);
                            if (track && subStreamPtr && !subStreamPtr->extradata.empty())
                                ass_process_codec_private(track, (const char*)subStreamPtr->extradata.data(),
                                                          (int)subStreamPtr->extradata.size());
                            spike.assLib = lib;
                            spike.assRen = ren;
                            spike.assTrack = track;
                            std::cout << "silo: subs libass track " << (track ? "created" : "FAILED") << std::endl;
                        }
                    }
                } else if (!subsStream) {
                    std::ifstream assFile(appDir + "/spike.ass");
                    if (assFile) {
                        std::string assData((std::istreambuf_iterator<char>(assFile)), std::istreambuf_iterator<char>());
                        auto* lib = ass_library_init();
                        if (lib) {
                            auto* ren = ass_renderer_init(lib);
                            if (ren) {
                                {
                                    std::ifstream fontFile(appDir + "/DejaVuSans.ttf", std::ios::binary);
                                    std::string fontData((std::istreambuf_iterator<char>(fontFile)), std::istreambuf_iterator<char>());
                                    if (!fontData.empty())
                                        ass_add_font(lib, "DejaVu Sans", fontData.data(), (int)fontData.size());
                                }
                                ass_set_frame_size(ren, 1920, 1080);
                                ass_set_fonts(ren, nullptr, "sans-serif", 0, nullptr, 0); // update=0: never sync-build fontconfig cache (hangs in jailer HOME)
                                auto* track = ass_read_memory(lib, (char*)assData.data(), assData.size(), nullptr);
                                spike.assLib = lib;
                                spike.assRen = ren;
                                spike.assTrack = track;
                                std::cout << "silo: libass " << (track ? "track loaded" : "track FAILED") << std::endl;
                            }
                        }
                    }
                }
#endif
                if (spike.mode == "switch") {
                    // The selected track plays first; the switch target is
                    // the first other audio stream (the demuxer now filters
                    // to one track, so the target is flipped explicitly).
                    spike.activeAudio.store(spike.audioIndex);
                    for (const auto& st : spike.demux.streams()) {
                        if (st.kind != player::StreamKind::Audio || st.index == spike.audioIndex) continue;
                        spike.secondAudioIndex = st.index;
                        break;
                    }
                    std::cout << "silo: switch mode, active audio stream=" << spike.audioIndex
                              << " target=" << spike.secondAudioIndex << std::endl;
                }
                // Luna config capture (detached thread; shared state outlives Spike).
                // Async pattern (LSCallOneReply blocked >8s on-TV with no log):
                // own GMainContext/GMainLoop, LSCall callback quits the loop,
                // 5s timeout via g_timeout_add quits it too.
                std::thread([](std::shared_ptr<ConfigState> cfg) {
                    struct LunaCtx {
                        GMainLoop* loop = nullptr;
                        std::string payload;
                    };
                    GMainContext* ctx = g_main_context_new();
                    GMainLoop* loop = g_main_loop_new(ctx, FALSE);
                    LunaCtx lctx;
                    lctx.loop = loop;
                    g_main_context_push_thread_default(ctx);
                    g_timeout_add(5000,
                                  [](gpointer data) -> gboolean {
                                      auto* c = (LunaCtx*)data;
                                      std::fprintf(stderr, "silo: luna getConfigs timeout\n");
                                      if (c->loop) g_main_loop_quit(c->loop);
                                      return FALSE;
                                  },
                                  &lctx);
                    g_main_context_pop_thread_default(ctx);
                    LSError lserr{};
                    LSErrorInit(&lserr);
                    LSHandle* sh = nullptr;
                    if (!LSRegister(nullptr, &sh, &lserr) || !sh) {
                        std::fprintf(stderr, "silo: LSRegister failed: %s\n", lserr.message ? lserr.message : "?");
                        LSErrorFree(&lserr);
                        g_main_loop_unref(loop);
                        g_main_context_unref(ctx);
                        return;
                    }
                    {
                        LSError eAttach{};
                        LSErrorInit(&eAttach);
                        if (!LSGmainContextAttach(sh, ctx, &eAttach)) {
                            std::fprintf(stderr, "silo: LSGmainContextAttach failed: %s\n",
                                         eAttach.message ? eAttach.message : "?");
                        }
                        LSErrorFree(&eAttach);
                    }
                    auto cb = [](LSHandle*, LSMessage* msg, void* c) -> bool {
                        auto* l = (LunaCtx*)c;
                        const char* payload = msg ? LSMessageGetPayload(msg) : nullptr;
                        if (payload) l->payload = payload;
                        std::fprintf(stderr, "silo: luna getConfigs reply %zu bytes\n", l->payload.size());
                        if (l->loop) g_main_loop_quit(l->loop);
                        return false;
                    };
                    LSError err2{};
                    LSErrorInit(&err2);
                    const bool called = LSCall(sh, "luna://com.webos.service.config/getConfigs",
                                   "{\"configNames\":[\"tv.model.*\",\"tv.nyx.*\"]}",
                                   cb, &lctx, nullptr, &err2);
                    std::fprintf(stderr, "silo: LSCall=%d err=%s\n",
                                 (int)called, err2.message ? err2.message : "(none)");
                    LSErrorFree(&err2);
                    if (called) g_main_loop_run(loop);
                    if (lctx.payload.empty())
                        std::fprintf(stderr, "silo: luna getConfigs no payload (timeout or failure)\n");
                    try {
                        auto j = nlohmann::json::parse(lctx.payload);
                        auto configs = j.value("configs", nlohmann::json::object());
                        // platformCode arrives as a STRING ("10") on webOS 10.3.1.
                        if (configs.contains("tv.nyx.platformCode")) {
                            const auto& pc = configs["tv.nyx.platformCode"];
                            if (pc.is_number())
                                cfg->platformCode.store(pc.get<int>());
                            else if (pc.is_string()) {
                                try { cfg->platformCode.store(std::stoi(pc.get<std::string>())); } catch (...) {}
                            }
                        }
                        if (configs.contains("tv.model.supportHDR") && configs["tv.model.supportHDR"].is_boolean())
                            cfg->supportHDR.store(configs["tv.model.supportHDR"].get<bool>());
                        std::string edid;
                        if (configs.contains("tv.model.edidType") && configs["tv.model.edidType"].is_string())
                            edid = configs["tv.model.edidType"].get<std::string>();
                        {
                            std::lock_guard<std::mutex> lk(cfg->m);
                            cfg->edidType = edid;
                        }
                    } catch (...) {
                        std::fprintf(stderr, "silo: luna config parse failed\n");
                    }
                    {
                        std::lock_guard<std::mutex> lk(cfg->m);
                        std::fprintf(stderr, "silo: luna config platformCode=%d edid=%s hdr=%d\n",
                                     cfg->platformCode.load(), cfg->edidType.c_str(), (int)cfg->supportHDR.load());
                    }
                    // shortcut: leak handle/loop/context on purpose. On-TV:
                    // LSUnregister after LSGmainDetach crashed the process
                    // (core dumps at every launch) right after a good reply.
                    // One-shot capture; process lifetime bounds the leak.
                }, spike.cfgState).detach();
                spike.active = true;
                spike.pipe = player::makeStarfishPipeline();
                spike.stageAt = std::chrono::steady_clock::now();
                std::cout << "silo: spike mode on (" << spike.mode << "), fixture opened" << std::endl;
            } else {
                std::cout << "silo: spike fixture open failed: " << err << std::endl;
            }
        }
    }
#endif

    // Debug API (Task 6): flag+token gated, loopback unless the LAN flag
    // is also set. Files live in the dev-mode app dir (override with
    // SILO_DEBUG_DIR); no env var substitutes for the files. Device port
    // 9999 (9998 is taken on the TV — Task 5), override SILO_DEBUG_PORT.
    debugapi::Server server;
    {
        const char* portEnv = std::getenv("SILO_DEBUG_PORT");
        uint16_t port = portEnv && *portEnv ? (uint16_t)std::atoi(portEnv) : 9999;
        debugapi::Config cfg = debugapi::loadConfig(appDir + "/debugapi.enabled",
                                                    appDir + "/debugapi.token",
                                                    appDir + "/debugapi.lan", port);
        server.setStateProvider([&surface, &spike] {
            debugapi::State s;
            s.route = spike.active ? "spike" : "hello";
            s.focusedElement = "hello";
            s.elements = {{"surface", "hello", "hello", 0, 0, surface.width(), surface.height(), true}};
            s.width = surface.width();
            s.height = surface.height();
            s.frames = surface.frames();
            s.presentErrors = surface.presentErrors();
#ifdef SILO_HAVE_FFMPEG
            if (spike.pipe) {
                s.player = player::pipelineStatsJson(spike.pipe->stats());
                try {
                    auto pj = nlohmann::json::parse(s.player);
                    std::lock_guard<std::mutex> clock(spike.cueMutex);
                    pj["cue"] = {{"visible", spike.cueVisible}, {"x", spike.cueX}, {"y", spike.cueY},
                                 {"w", spike.cueW}, {"h", spike.cueH}, {"ptsNs", spike.lastCuePtsNs}};
                    pj["spikeMode"] = spike.mode;
                    pj["subtitlePackets"] = spike.subtitlePackets;
                    pj["bitmapCues"] = spike.bitmapCues.size();
                    pj["subDecoded"] = spike.subDec.packetsDecoded();
                    pj["spikeStage"] = spike.stage;
                    pj["platformCode"] = spike.cfgState->platformCode.load();
                    pj["supportHDR"] = spike.cfgState->supportHDR.load();
                    {
                        std::lock_guard<std::mutex> lk(spike.cfgState->m);
                        pj["edidType"] = spike.cfgState->edidType;
                    }
                    pj["activeAudioStream"] = spike.activeAudio.load();
                    pj["seek2Done"] = spike.seek2Done.load();
                    pj["audioSwitched"] = spike.switched.load();
                    pj["audioSwitchOk"] = spike.switchOk.load();
                    pj["seekDone"] = spike.seekDone.load();
                    pj["seekOk"] = spike.seekOk.load();
                    pj["framesAtSeek"] = spike.framesAtSeek;
                    // hdrApplied reflects eventual wire success (stats hdrInfoOk),
                    // not the synchronous setHdrInfo() return (may be deferred).
                    pj["hdrApplied"] = pj.value("hdrInfoOk", uint64_t{0}) > 0;
                    pj["hdrType"] = spike.videoTransfer == 16 ? "HDR10" : (spike.videoTransfer == 18 ? "HLG" : "none");
                    const auto rt = surface.renderTiming();
                    const auto sw = surface.swapTiming();
                    pj["renderMs"] = {{"avg", rt.avgMs}, {"max", rt.maxMs}, {"p95", rt.p95Ms}, {"n", rt.samples}};
                    pj["swapMs"] = {{"avg", sw.avgMs}, {"max", sw.maxMs}, {"p95", sw.p95Ms}, {"n", sw.samples}};
                    s.player = pj.dump();
                } catch (...) {
                }
            }
            if (spike.active && spike.stage == 4) {
                // Surface spike failure in player JSON for /state asserts.
                if (s.player == "{}") s.player = "{\"error\":\"" + spike.error + "\"}";
            }
            if (surface.exportedReady()) {
                // Fold export state into the player object log-wise via route tag.
                s.route += ":exported";
            }
#endif
            return s;
        });
        server.setScreenshotProvider([&surface](std::string& png) { return surface.captureFramePNG(png); });
        server.setKeyHandler([](ui::RemoteKey key) {
            // M0 hello handler: echo only; the shell runtime owns the keys
            // on the shell route (M2 Task 4).
            std::cerr << "silo: input key " << static_cast<int>(key) << std::endl;
            return true;
        });
        if (!server.start(cfg))
            std::cout << "silo: debug server not started (no flag/token; frame loop continues)" << std::endl;
    }
    std::cout << "silo: hello frame loop starting" << std::endl;
    for (;;) {
        surface.drawFrame();
        server.serviceScreenshot(); // EGL-affine capture for /screenshot
        surface.dispatchEvents(spike.nextWaitMs);
#ifdef SILO_HAVE_FFMPEG
        if (spike.active) {
            spike.nextWaitMs = 16;
            const auto monoNs = [] {
                return std::chrono::duration_cast<std::chrono::nanoseconds>(
                           std::chrono::steady_clock::now().time_since_epoch())
                    .count();
            };
            const auto msSince = [](const std::chrono::steady_clock::time_point& t) {
                return std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::steady_clock::now() - t)
                    .count();
            };
            auto fail = [&](const std::string& why) {
                spike.stage = 4;
                spike.error = why;
                std::cerr << "silo-spike: FAILED stage=" << spike.stage << " " << why << std::endl;
                server.logLine("spike-failed: " + why);
            };
            auto doSeek = [&](int64_t targetNs) -> bool {
                spike.videoQ.clear();
                spike.audioQ.clear();
                spike.pendingTranscoded.clear();
                spike.hasPendingPkt = false; // retained packet belongs to the old position
                spike.sched.onSeek();
                spike.eosSent = false;
                spike.eosAttempts = 0;
                spike.eosBefore = 0;
                surface.clearOverlay();
                {
                    std::lock_guard<std::mutex> clock(spike.cueMutex);
                    spike.cueVisible = false;
                }
                if (spike.dvOff && !spike.converter.reset()) {
                    fail("DV-off converter reset failed");
                    return false;
                }
                spike.seekLogTargetNs = targetNs;
                const bool flushed = spike.pipe->flush();
                const bool seeked = spike.demux.seekToNs(targetNs);
                if (seeked) spike.pipe->armSeek();
                spike.seekOk.store(flushed && seeked);
                server.logLine(std::string("spike: seek->") + std::to_string(targetNs) +
                               " flush=" + (flushed ? "ok" : "FAIL") + " demuxseek=" + (seeked ? "ok" : "FAIL"));
                std::cout << "silo-spike: seek target=" << targetNs << " flushed=" << flushed
                          << " seeked=" << seeked << std::endl;
                return true;
            };
            // Shared by stage 1 (feed) and stage 2 (drain): presentation
            // keeps advancing after the feed stage exits, so cues must
            // render in both stages or late cues are missed.
            auto renderCueOverlay = [&](int64_t ptsNs) {
                // Bitmap cues take precedence over the libass overlay
                // while their time window is active (native bitmap size,
                // position scaled video->1920x1080). Cue fields mirror
                // the libass path so /state asserts work for both.
                bool bitmapActive = false;
                if (!spike.bitmapCues.empty() && ptsNs >= 0) {
                    const int64_t nowMs = ptsNs / 1000000;
                    for (const auto& cue : spike.bitmapCues) {
                        if (nowMs >= cue.startMs && nowMs < cue.endMs) {
                            const int sx = (int)((int64_t)cue.x * 1920 / std::max(1, spike.videoW));
                            const int sy = (int)((int64_t)cue.y * 1080 / std::max(1, spike.videoH));
                            surface.setOverlay(cue.rgba, cue.w, cue.h, sx, sy);
                            std::lock_guard<std::mutex> clock(spike.cueMutex);
                            spike.cueVisible = true;
                            spike.cueX = sx; spike.cueY = sy;
                            spike.cueW = cue.w; spike.cueH = cue.h;
                            bitmapActive = true;
                            break;
                        }
                    }
                    if (!bitmapActive) {
                        surface.clearOverlay();
                        std::lock_guard<std::mutex> clock(spike.cueMutex);
                        spike.cueVisible = false;
                    }
                }
#ifdef SILO_HAVE_LIBASS
                if (!bitmapActive && spike.assRen && spike.assTrack && ptsNs >= 0 &&
                    ptsNs != spike.lastCuePtsNs) {
                    spike.lastCuePtsNs = ptsNs;
                    int changed = 0;
                    ASS_Image* img = ass_render_frame((ASS_Renderer*)spike.assRen, (ASS_Track*)spike.assTrack,
                                                      ptsNs / 1000000, &changed);
                    bool anyImg = false;
                    int ux0 = 1920, uy0 = 1080, ux1 = 0, uy1 = 0;
                    std::vector<uint8_t> canvas;
                    if (img) {
                        canvas.assign(1920u * 1080u * 4u, 0);
                        for (ASS_Image* im = img; im; im = im->next) {
                            if (!im->bitmap || im->w <= 0 || im->h <= 0) continue;
                            anyImg = true;
                            ux0 = std::min(ux0, im->dst_x);
                            uy0 = std::min(uy0, im->dst_y);
                            ux1 = std::max(ux1, im->dst_x + im->w);
                            uy1 = std::max(uy1, im->dst_y + im->h);
                            for (int yy = 0; yy < im->h; ++yy) {
                                const int dy = im->dst_y + yy;
                                if (dy < 0 || dy >= 1080) continue;
                                for (int xx = 0; xx < im->w; ++xx) {
                                    const int dx = im->dst_x + xx;
                                    if (dx < 0 || dx >= 1920) continue;
                                    const uint8_t a = im->bitmap[(size_t)yy * im->stride + xx];
                                    if (!a) continue;
                                    uint8_t* px4 = &canvas[((size_t)dy * 1920 + dx) * 4];
                                    px4[0] = 255; px4[1] = 255; px4[2] = 255;
                                    if (a > px4[3]) px4[3] = a;
                                }
                            }
                        }
                    }
                    if (anyImg) {
                        surface.setOverlay(canvas, 1920, 1080, 0, 0);
                        std::lock_guard<std::mutex> clock(spike.cueMutex);
                        spike.cueVisible = true;
                        spike.cueX = ux0;
                        spike.cueY = uy0;
                        spike.cueW = ux1 - ux0;
                        spike.cueH = uy1 - uy0;
                    } else {
                        surface.clearOverlay();
                        std::lock_guard<std::mutex> clock(spike.cueMutex);
                        spike.cueVisible = false;
                    }
                }
#endif
            };
            if (spike.stage == 0) { // wait for exported window id
                if (surface.exportedReady()) {
                    const auto* v = spike.demux.findStream(player::StreamKind::Video);
                    const auto* a = audioStreamAt(spike.demux, spike.audioIndex);
                    if (v) spike.videoIndex = v->index;
                    player::LoadSpec spec;
                    spec.windowId = surface.exportedWindowId();
                    spec.videoCodec = v ? player::pipelineCodecName(v->codecName) : "";
                    spec.width = v ? v->width : 0;
                    spec.height = v ? v->height : 0;
                    spec.fpsRate = v ? v->fpsRate : 0;
                    spec.fpsScale = v ? v->fpsScale : 0;
                    std::string softwareWire;
                    if (spike.mode == "transcode" && a) { // Kodi parity: declare AC3, feed transcoded
                        const bool tc = spike.transcoder.open(a->codecName, a->sampleRate, a->channels);
                        if (tc) softwareWire = "AC3";
                        server.logLine(std::string("spike: transcode open=") + (tc ? "ok" : "FAILED") + " src=" + a->codecName);
                    }
                    spike.audioRoute = player::makeAudioRoute(
                        a ? a->index : -1, a ? a->codecName : "", a ? audioOptInfo(*a) : "", softwareWire);
                    if ((spike.mode == "noaudio" || spike.mode == "lateaudio") && a) {
                        // experiment: audio present in file, undeclared at Load
                        spike.audioRoute.wireCodec.clear();
                    }
                    if (a && spike.audioRoute.wireCodec == "DTS") { // Kodi :900-916 variants
#ifdef AV_PROFILE_DTS_HD_MA_X
                        if (a->profile == AV_PROFILE_DTS_HD_MA_X ||
                            a->profile == AV_PROFILE_DTS_HD_MA_X_IMAX)
                            spike.audioRoute.wireCodec = "DTSX";
#endif
#ifdef AV_PROFILE_DTS_ES
                        if (a->profile == AV_PROFILE_DTS_ES) spike.audioRoute.wireCodec = "DTSE";
#endif
                    }
                    spec.audioCodec = spike.audioRoute.wireCodec;
                    spec.needAudio = !spec.audioCodec.empty();
                    spec.audioOptJson = spike.audioRoute.optInfoJson;
                    const std::string routeError = player::audioRouteError(spike.audioRoute);
                    if (a) {
                        // Source and wire codec are recorded independently.
                        server.logLine("spike: audio route stream=" + std::to_string(spike.audioRoute.streamIndex) +
                                       " source=" + spike.audioRoute.sourceCodec +
                                       " wire=" + (spike.audioRoute.wireCodec.empty() ? "(none)" : spike.audioRoute.wireCodec) +
                                       " software=" + (spike.audioRoute.softwareOutput ? "1" : "0"));
                    }
                    bool dvBlocked = false;
                    if (v && v->hasDovi) {
                        // Kodi parity: signal the DV profile the demuxer saw,
                        // but only when the record describes the stream we
                        // actually feed. Ambiguous DV is not signalled.
                        const auto& dv = v->dovi;
                        int videoTracks = 0;
                        for (const auto& st2 : spike.demux.streams())
                            if (st2.kind == player::StreamKind::Video) videoTracks++;
                        const player::DoviRoute route =
                            player::classifyDovi(dv, v->codecName, videoTracks);
                        if (spike.dvOff) {
                            if (route == player::DoviRoute::DvOnly) {
                                dvBlocked = true;
                                fail("Dolby Vision required (profile " + std::to_string(dv.profile) +
                                     " has no HDR10/HLG base layer)");
                            } else if (route == player::DoviRoute::None) {
                                dvBlocked = true;
                                fail("Dolby Vision metadata not usable and no verified base route");
                            } else if (v->codecName == "av1") {
                                dvBlocked = true;
                                fail("DV-off AV1 Dolby OBU strip not implemented");
                            } else if (!spike.converter.active()) {
                                dvBlocked = true;
                                fail("DV-off requires the Annex-B converter");
                            } else if (dv.profile == 7) {
                                dvBlocked = true;
                                fail("P7 DV-off not verified; use native Dolby Vision");
                            } else {
                                server.logLine("spike: DV off - playing HDR10/HLG base layer, RPU/EL stripped");
                            }
                        } else if (route != player::DoviRoute::None) {
                            server.logLine("spike: DV native profile=" + std::to_string(dv.profile) +
                                           " el=" + (dv.elPresent ? "1" : "0") +
                                           " ccid=" + std::to_string(dv.blSignalCompatibilityId) +
                                           " dvOnly=" + (route == player::DoviRoute::DvOnly ? "1" : "0") +
                                           " audio=" + (a ? a->codecName : "none"));
                            spec.dolbyProfile = dv.profile;
                            // EL is only signalled as dual when it is in the
                            // single track we feed (separate EL track is not).
                            spec.dolbyDualTrack = dv.elPresent;
                        } else {
                            dvBlocked = true;
                            fail("Dolby Vision metadata not usable (codec=" + v->codecName +
                                 " profile=" + std::to_string(dv.profile) +
                                 " ccid=" + std::to_string(dv.blSignalCompatibilityId) + ")");
                            server.logLine("spike: DV record not signalled (codec=" + v->codecName +
                                           " profile=" + std::to_string(dv.profile) +
                                           " rpu=" + (dv.rpuPresent ? "1" : "0") +
                                           " bl=" + (dv.blPresent ? "1" : "0") +
                                           " el=" + (dv.elPresent ? "1" : "0") +
                                           " videoTracks=" + std::to_string(videoTracks) + ")");
                        }
                    } else if (v && player::hasDolbyVisionTag(v->codecTag)) {
                        dvBlocked = true;
                        fail("Dolby Vision tag " + v->codecTag + " without DOVI metadata");
                    }
                    if (dvBlocked) {
                        // fail() already recorded the reason; never Load an
                        // unverified DV/base route.
                    } else if (!routeError.empty()) {
                        fail("audio route: " + routeError);
                    } else if (spec.videoCodec.empty()) {
                        fail("unsupported/no video codec");
                    } else {
                        std::string err;
                        const bool loadOk = spike.pipe->load(spec, err);
                        std::fprintf(stderr, "silo-spike: load returned ok=%d err=%s\n", (int)loadOk, err.c_str());
                        if (loadOk) {
                            spike.stage = 1;
                            spike.stageAt = std::chrono::steady_clock::now();
                            server.logLine("spike: load sent window=" + spec.windowId);
                            if (spike.mode == "hdr" && v) {
                                nlohmann::json hdr;
                                hdr["hdrType"] = v->colorTransfer == 16 ? "HDR10" : (v->colorTransfer == 18 ? "HLG" : "none");
                                nlohmann::json sei;
                                if (v->hasMasteringPrimaries) {
                                    sei["displayPrimariesX0"] = v->primX[1];
                                    sei["displayPrimariesY0"] = v->primY[1];
                                    sei["displayPrimariesX1"] = v->primX[2];
                                    sei["displayPrimariesY1"] = v->primY[2];
                                    sei["displayPrimariesX2"] = v->primX[0];
                                    sei["displayPrimariesY2"] = v->primY[0];
                                    sei["whitePointX"] = v->whiteX;
                                    sei["whitePointY"] = v->whiteY;
                                }
                                if (v->hasMasteringLuminance) {
                                    sei["minDisplayMasteringLuminance"] = v->minLuminanceX10000;
                                    sei["maxDisplayMasteringLuminance"] = v->maxLuminanceX10000;
                                }
                                if (v->hasContentLight) {
                                    sei["maxContentLightLevel"] = v->maxCLL;
                                    sei["maxPicAverageLightLevel"] = v->maxFALL;
                                }
                                if (sei.empty()) {
                                    server.logLine("spike: hdr no SEI metadata, TV self-detect (Kodi behavior)");
                                } else {
                                    hdr["sei"] = sei;
                                    hdr["vui"] = {{"transferCharacteristics", v->colorTransfer},
                                                  {"colorPrimaries", v->colorPrimaries},
                                                  {"matrixCoeffs", v->colorSpace},
                                                  {"videoFullRangeFlag", v->colorRange == 2}}; // AVCOL_RANGE_JPEG
                                    const bool ok = spike.pipe->setHdrInfo(hdr.dump());
                                    spike.hdrApplied.store(ok);
                                    const auto hst = spike.pipe->stats();
                                    server.logLine(std::string("spike: setHdrInfo=") +
                                                   (hst.hdrInfoOk > 0 ? "ok" : (ok ? "deferred" : "FAILED")) +
                                                   " hdrInfoSent=" + std::to_string(hst.hdrInfoSent) +
                                                   " hdrInfoOk=" + std::to_string(hst.hdrInfoOk));
                                }
                            }
                        } else {
                            fail("load: " + err);
                        }
                    }
                } else if (msSince(spike.stageAt) > 5000) {
                    fail("timeout waiting for exported window id");
                }
            } else if (spike.stage == 1) { // feed
                const auto st = spike.pipe->stats();
                // Only valid presentation samples reach the scheduler; an
                // unknown clock must never be treated as zero.
                if (st.presentationPtsNs >= 0) spike.sched.onPresentation(st.presentationPtsNs);
                renderCueOverlay(st.presentationPtsNs);
                if (spike.mode == "lateaudio" && !spike.lateAudioOk.load() && st.frameReady >= 3 &&
                    spike.lateAudioAttempts < 3) {
                    spike.lateAudioAttempts++;
                    const auto* a = audioStreamAt(spike.demux, spike.audioIndex);
                    if (a) {
                        const player::AudioRoute route = attachAudioRoute(*a);
                        const std::string routeError = player::audioRouteError(route);
                        const bool ok = routeError.empty() &&
                                        spike.pipe->changeAudioCodec(route.wireCodec, route.optInfoJson);
                        if (ok) {
                            spike.audioRoute = route;
                            spike.lateAudioOk.store(true);
                            server.logLine("spike: lateAudio attach ok source=" + route.sourceCodec +
                                           " wire=" + route.wireCodec);
                        } else {
                            server.logLine("spike: lateAudio attach FAILED" +
                                           (routeError.empty() ? std::string() : " route: " + routeError));
                        }
                        std::cout << "silo-spike: lateAudio attach -> " << ok << std::endl;
                    }
                }
                if (spike.mode == "switch" && !spike.switched.load() &&
                    spike.secondAudioIndex >= 0 && st.frameReady >= 3 && spike.switchAttempts < 3) {
                    spike.switchAttempts++;
                    const player::StreamInfo* second = audioStreamAt(spike.demux, spike.secondAudioIndex);
                    const player::AudioRoute route = second ? attachAudioRoute(*second) : player::AudioRoute{};
                    const std::string routeError = player::audioRouteError(route);
                    // Call FIRST; only on success flush queued old-track
                    // audio and flip demuxer selection (no false switch).
                    bool ok = false;
                    if (!routeError.empty()) {
                        server.logLine("spike: audio switch route rejected: " + routeError);
                    } else {
                        ok = spike.pipe->changeAudioCodec(route.wireCodec, route.optInfoJson);
                    }
                    if (ok) {
                        spike.audioQ.clear();
                        if (spike.hasPendingPkt && spike.pendingPkt.kind == player::StreamKind::Audio)
                            spike.hasPendingPkt = false;
                        spike.demux.selectAudioStream(spike.secondAudioIndex);
                        spike.audioIndex = spike.secondAudioIndex;
                        spike.audioRoute = route;
                        spike.activeAudio.store(spike.secondAudioIndex);
                        spike.switched.store(true);
                        spike.switchOk.store(true);
                        server.logLine("spike: audio switch ok source=" + route.sourceCodec +
                                       " wire=" + route.wireCodec + " (queue flushed, selection flipped)");
                    } else {
                        server.logLine("spike: audio switch FAILED (selection unchanged, retrying)");
                    }
                    std::cout << "silo-spike: audio switch -> " << ok << std::endl;
                }
                if (spike.mode == "seek" && !spike.seekDone.load() && st.frameReady >= 3) {
                    spike.seekDone.store(true);
                    spike.framesAtSeek = st.frameReady;
                    doSeek(1200000000LL);
                } else if (spike.mode == "seek" && spike.seekDone.load() && !spike.seek2Done.load() &&
                           st.frameReady >= spike.framesAtSeek + 3) {
                    spike.seek2Done.store(true);
                    doSeek(300000000LL);
                }
                // Fill queues from demux until full/EOF (bounded). A packet
                // rejected by the queue is retained and retried; memory is
                // bounded here, feed-ahead pacing lives in the scheduler.
                while (!spike.demux.eof()) {
                    if (!spike.pendingTranscoded.empty()) {
                        if (spike.audioQ.push(std::move(spike.pendingTranscoded.front())) ==
                            player::PushResult::Ok)
                            spike.pendingTranscoded.pop_front();
                        else
                            break;
                        continue;
                    }
                    if (spike.hasPendingPkt) {
                        player::PacketQueue& pq =
                            spike.pendingPkt.kind == player::StreamKind::Video ? spike.videoQ : spike.audioQ;
                        if (pq.push(std::move(spike.pendingPkt)) == player::PushResult::Ok)
                            spike.hasPendingPkt = false;
                        else
                            break;
                        continue;
                    }
                    player::Packet pkt;
                    if (!spike.demux.readNext(pkt)) {
                        if (!spike.demux.eof() && !spike.demux.error().empty())
                            fail("demux: " + spike.demux.error());
                        break;
                    }
                    if (pkt.kind == player::StreamKind::Video && spike.videoIndex >= 0 &&
                        pkt.streamIndex != spike.videoIndex) {
                        continue; // other video track (e.g. separate DV EL): not fed
                    }
                    if (pkt.kind == player::StreamKind::Video && spike.converter.active()) {
                        player::Packet converted;
                        if (!spike.converter.convert(pkt, converted)) {
                            fail("bitstream convert failed");
                            break;
                        }
                        pkt = std::move(converted);
                    }
                    if (pkt.kind == player::StreamKind::Subtitle) {
                        spike.subtitlePackets++;
                        if (spike.mode == "subs" && spike.subDec.isOpen() &&
                            pkt.streamIndex == spike.subStreamIndex) {
                            player::DecodedSubtitle out;
                            if (spike.subDec.decode(pkt, out)) {
                                for (const auto& c : out.text) {
#ifdef SILO_HAVE_LIBASS
                                    if (spike.assTrack)
                                        ass_process_chunk((ASS_Track*)spike.assTrack, c.ass.data(),
                                                          (int)c.ass.size(), c.startMs, c.durationMs);
#endif
                                }
                                for (const auto& b : out.bitmaps) {
                                    Spike::BitmapCue cue;
                                    cue.rgba = b.rgba;
                                    cue.x = b.x; cue.y = b.y; cue.w = b.w; cue.h = b.h;
                                    cue.startMs = b.startMs;
                                    cue.endMs = b.startMs + b.durationMs;
                                    spike.bitmapCues.push_back(std::move(cue));
                                }
                            }
                        }
                        continue;
                    }
                    if (pkt.kind == player::StreamKind::Video && spike.seekLogTargetNs >= 0) {
                        server.logLine("spike: post-seek first video pkt ptsNs=" + std::to_string(pkt.ptsNs) +
                                       " feedPtsNs=" + std::to_string(pkt.feedPtsNs()) +
                                       " targetNs=" + std::to_string(spike.seekLogTargetNs));
                        spike.seekLogTargetNs = -1;
                    }
                    if (spike.mode == "transcode" && pkt.kind == player::StreamKind::Audio) {
                        std::vector<player::Packet> outs;
                        if (!spike.transcoder.transcode(pkt, outs)) { fail("audio transcode failed"); break; }
                        bool full = false;
                        for (size_t oi = 0; oi < outs.size(); ++oi) {
                            auto& o = outs[oi];
                            if (o.size() > spike.audioQ.limits().maxBytes) { fail("transcoded packet larger than queue byte cap"); break; }
                            if (spike.audioQ.push(std::move(o)) != player::PushResult::Ok) {
                                for (size_t k = oi; k < outs.size(); ++k)
                                    spike.pendingTranscoded.push_back(std::move(outs[k]));
                                full = true;
                                break;
                            }
                        }
                        if (full) break;
                        continue;
                    }
                    if (pkt.kind == player::StreamKind::Audio) {
                        // Muted modes: never let unsendable audio fill the
                        // queue and stall video demux.
                        if (spike.mode == "noaudio" || spike.mode == "declonly") continue;
                        if (spike.mode == "lateaudio" && !spike.lateAudioOk.load()) {
                            // Bounded preroll: keep the newest audio, drop the
                            // oldest on pressure (pre-attach audio is not fed).
                            while (true) {
                                const auto r = spike.audioQ.push(std::move(pkt));
                                if (r == player::PushResult::Ok) break;
                                // Bounded preroll: evict the oldest only under
                                // real capacity pressure.
                                if (!spike.audioQ.discardOldest()) break;
                            }
                            continue;
                        }
                    }
                    player::PacketQueue& q = pkt.kind == player::StreamKind::Video ? spike.videoQ : spike.audioQ;
                    // A packet bigger than the byte cap can never be accepted:
                    // fail now instead of retrying it forever behind a full queue.
                    if (pkt.size() > q.limits().maxBytes) fail("packet larger than queue byte cap");
                    const player::PushResult pr = q.push(std::move(pkt));
                    if (pr != player::PushResult::Ok) {
                        if (pr == player::PushResult::FullBytes && q.empty())
                            fail("packet larger than queue byte cap");
                        spike.pendingPkt = std::move(pkt);
                        spike.hasPendingPkt = true;
                        break;
                    }
                }
                auto tryFeed = [&](player::PacketQueue& q) {
                    const player::Packet* head = q.head();
                    if (!head) return;
                    // Host-testable route invariant: never hand the pipeline an
                    // audio packet from a stream other than the active route.
                    if (head->kind == player::StreamKind::Audio &&
                        !player::packetBelongsToAudioRoute(spike.audioRoute, *head)) {
                        fail("audio route invariant: fed stream " + std::to_string(head->streamIndex) +
                             " != active " + std::to_string(spike.audioRoute.streamIndex));
                        return;
                    }
                    const auto r = spike.pipe->feed(*head);
                    if (r == player::FeedResult::Ok) {
                        if (spike.mode == "overwrite" && head->data) {
                            // Lifetime experiment: destroy the submitted
                            // bytes right after Ok (simulates immediate
                            // buffer reuse). Retained mode never does this.
                            std::memset(const_cast<char*>(head->data->data()), 0xFF, head->data->size());
                            spike.overwritten++;
                        }
                        spike.sched.onAccepted(head->kind, *head);
                        q.popAccepted();
                    } else if (r == player::FeedResult::BufferFull) {
                        spike.bufferFullRetries++;
                        spike.sched.onBufferFull(head->kind, monoNs());
                    } else if (r == player::FeedResult::Error) {
                        fail("feed error");
                    }
                    // BufferFull: retain head, retry next loop iteration.
                };
                if (spike.stage == 1 && st.startupFailed) fail("Play rejected by pipeline");
                if (spike.stage == 1 && !st.loaded) {
                    if (msSince(spike.stageAt) > 15000) fail("LOADCOMPLETED timeout");
                }
                if (spike.stage == 1 && !(st.loaded && st.playing)) {
                    // Kodi feeds only after LOADCOMPLETED -> Play(). Packets
                    // stay queued; never call the ABI before the pipeline is
                    // playing (observed wedge class in the lifetime spike).
                } else if (spike.stage == 1 && spike.mode == "vfirst") {
                    // Experiment: starve audio until the video queue is empty
                    // (tests whether audio-before/with-video breaks VPx/AV1).
                    for (int i = 0; i < 64 && spike.stage == 1 && spike.videoQ.head(); ++i)
                        tryFeed(spike.videoQ);
                    if (spike.stage == 1 && !spike.videoQ.head()) tryFeed(spike.audioQ);
                } else if (spike.stage == 1 && spike.mode == "lateaudio") {
                    tryFeed(spike.videoQ);
                    if (spike.lateAudioOk.load()) tryFeed(spike.audioQ);
                } else if (spike.stage == 1 && (spike.mode == "noaudio" || spike.mode == "declonly")) {
                    tryFeed(spike.videoQ); // audio packets stay queued, never fed
                } else if (spike.stage == 1 && spike.mode == "pressure") {
                    // Drain as fast as the pipeline accepts; count refusals.
                    for (int i = 0; i < 64 && spike.stage == 1 && (spike.videoQ.head() || spike.audioQ.head()); ++i) {
                        const uint64_t before = spike.bufferFullRetries;
                        tryFeed(spike.videoQ);
                        if (spike.stage == 1) tryFeed(spike.audioQ);
                        if (spike.bufferFullRetries > before) break;
                    }
                } else {
                    // Bounded multi-packet pump: per-stream lead targets,
                    // video setup before dependent audio, decode order per
                    // stream, per-stream backoff on BufferFull. Work per wake
                    // is capped by attempts and elapsed time.
                    const player::FeedPumpResult pump = spike.sched.pump(
                        monoNs(), spike.videoQ, spike.audioQ,
                        [&](player::FeedChoice, const player::Packet& p) {
                            player::FeedOutcome out;
                            const int64_t startedNs = monoNs();
                            const auto r = spike.pipe->feed(p);
                            out.elapsedNs = monoNs() - startedNs;
                            if (r == player::FeedResult::Ok) {
                                if (spike.mode == "overwrite" && p.data) {
                                    std::memset(const_cast<char*>(p.data->data()), 0xFF, p.data->size());
                                    spike.overwritten++;
                                }
                                out.attempt = player::FeedAttempt::Accepted;
                            } else if (r == player::FeedResult::BufferFull) {
                                spike.bufferFullRetries++;
                                out.attempt = player::FeedAttempt::Refused;
                            } else {
                                out.attempt = player::FeedAttempt::Failed;
                            }
                            return out;
                        });
                    if (pump.failed) fail("feed error");
                    const int64_t waitNs =
                        spike.sched.nextWakeDelayNs(monoNs(), spike.videoQ, spike.audioQ);
                    spike.nextWaitMs = (int)std::min<int64_t>((waitNs + 999999) / 1000000, 16);
                }
                if (spike.stage == 1 && spike.demux.eof() && spike.videoQ.empty() &&
                    (spike.mode == "noaudio" || spike.mode == "declonly" || (spike.mode == "lateaudio" && !spike.lateAudioOk.load()) || spike.audioQ.empty())) {
                    spike.stage = 2;
                    spike.stageAt = std::chrono::steady_clock::now();
                    server.logLine("spike: all packets accepted, draining mode=" + spike.mode + " overwritten=" + std::to_string(spike.overwritten) + " bufferFullRetries=" + std::to_string(spike.bufferFullRetries));
                }
            } else if (spike.stage == 2) { // drain then EOS/unload
                const auto st = spike.pipe->stats();
                // lateaudio: frames only appear during drain on this
                // firmware, so attach audio here (before EOS) and feed it.
                if (spike.mode == "lateaudio" && !spike.lateAudioOk.load() && st.frameReady >= 1 &&
                    spike.lateAudioAttempts < 3) {
                    spike.lateAudioAttempts++;
                    const auto* a = audioStreamAt(spike.demux, spike.audioIndex);
                    if (a) {
                        const player::AudioRoute route = attachAudioRoute(*a);
                        const std::string routeError = player::audioRouteError(route);
                        const bool ok = routeError.empty() &&
                                        spike.pipe->changeAudioCodec(route.wireCodec, route.optInfoJson);
                        std::cout << "silo-spike: lateAudio attach (drain) -> " << ok << std::endl;
                        if (ok) {
                            spike.audioRoute = route;
                            spike.lateAudioOk.store(true);
                            server.logLine("spike: lateAudio attach ok in drain source=" + route.sourceCodec +
                                           " wire=" + route.wireCodec);
                        }
                    }
                }
                if (spike.mode == "lateaudio" && spike.lateAudioOk.load()) {
                    while (const player::Packet* head = spike.audioQ.head()) {
                        if (spike.pipe->feed(*head) != player::FeedResult::Ok) break;
                        spike.sched.onAccepted(head->kind, *head);
                        spike.audioQ.popAccepted();
                    }
                }
                renderCueOverlay(st.presentationPtsNs);
                // Seek-mode sequencing: post-seek frames trickle in only
                // during drain (all packets were feed-ahead accepted before
                // seek 1, stage 1 exits at once). Once the seek-1 landing
                // PTS is observed, fire seek 2 from here and re-enter feed.
                if (spike.mode == "seek" && spike.seekDone.load() && !spike.seek2Done.load() &&
                    st.presentationPtsNs >= 1000000000LL) {
                    spike.seek2Done.store(true);
                    server.logLine("spike: seek2 from drain stage");
                    if (doSeek(300000000LL)) {
                        spike.stage = 1;
                        spike.stageAt = std::chrono::steady_clock::now();
                    }
                } else if (!spike.eosSent) {
                    // Request-before-call bookkeeping: snapshot the
                    // ENDOFSTREAM count so a completion from an earlier
                    // segment can never satisfy this request.
                    if (spike.videoQ.empty() && spike.audioQ.empty()) {
                        spike.eosBefore = st.endOfStream;
                        const bool eosOk = spike.pipe->pushEos();
                        if (eosOk) {
                            spike.eosSent = true;
                            spike.eosRequestedAt = std::chrono::steady_clock::now();
                        } else if (++spike.eosAttempts >= 3) {
                            fail("pushEos failed");
                        }
                        server.logLine(std::string("spike: eos requested ok=") + (eosOk ? "1" : "0"));
                    } else if (msSince(spike.stageAt) > 15000) {
                        fail("media drain timeout");
                    }
                } else if (st.endOfStream > spike.eosBefore) {
                    // Fresh completion for this request: unload with the
                    // bounded watchdog. No synthetic post-EOS sleep.
                    server.logLine(
                        "spike: eos settled presentationNs=" + std::to_string(st.presentationPtsNs) +
                        " videoAcceptedEndNs=" +
                        std::to_string(spike.sched.acceptedEndNs(player::StreamKind::Video)) +
                        " audioAcceptedEndNs=" +
                        std::to_string(spike.sched.acceptedEndNs(player::StreamKind::Audio)));
                    std::string err;
                    const bool unloaded = spike.pipe->unload(1500, err);
                    if (!unloaded) {
                        fail("unload failed: " + err);
                    } else {
                        spike.stage = 3;
                        server.logLine(std::string("spike: done frameReady=") +
                                       std::to_string(spike.pipe->stats().frameReady) +
                                       " unloadOk=1");
                        std::cout << "silo-spike: done" << std::endl;
                    }
                } else if (msSince(spike.eosRequestedAt) > 10000) {
                    fail("EOS completion timeout");
                }
            }
        }
#endif
    }
#endif
    return 0;
}
