#include <chrono>
#include <filesystem>
#include <cstring>
#include <fstream>
#include <iostream>
#include <string>

#include "version.hpp"

#ifdef SILO_HAVE_FFMPEG
#define __STDC_CONSTANT_MACROS // FFmpeg headers require this in C++ (Kodi patch 002)
extern "C" { // FFmpeg 8 headers carry no extern "C" guards (Kodi wraps likewise)
#include <libavutil/avutil.h>
#include <libavformat/avformat.h>
}
#endif

#ifdef SILO_HAVE_LIBASS
extern "C" {
#include <ass/ass.h>
}
#endif

#ifdef TARGET_WEBOS
#include <cstdlib>

#include "platform/debug_server.hpp"
#include "platform/surface.hpp"
#ifdef SILO_HAVE_FFMPEG
#include "player/bitstream.hpp"
#include "player/demuxer.hpp"
#include "player/load_payload.hpp"
#include "player/packet_queue.hpp"
#include "player/pipeline_adapter.hpp"
#endif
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
    struct Spike {
        bool active = false;
        int stage = 0; // 0 wait-export, 1 feed, 2 drain, 3 done, 4 failed
        player::Demuxer demux;
        player::AnnexBConverter converter;
        player::PacketQueue videoQ, audioQ;
        std::unique_ptr<player::PipelineAdapter> pipe;
        std::string error;
        uint64_t subtitlePackets = 0;
        std::string mode = "retain"; // spike.mode file: retain|overwrite|pressure
        uint64_t bufferFullRetries = 0;
        uint64_t overwritten = 0;
        int waitMs = 0;
        int drainMs = 0;
        bool eosSent = false;
    } spike;
#ifdef SILO_HAVE_FFMPEG
    {
        std::error_code ec;
        const bool enabled = std::filesystem::exists(appDir + "/spike.enabled", ec) &&
                             std::filesystem::exists(appDir + "/fixture.mkv", ec);
        if (enabled) {
            std::string err;
            {
                std::ifstream modeFile(appDir + "/spike.mode");
                std::string m;
                if (modeFile && std::getline(modeFile, m)) {
                    while (!m.empty() && (m.back() == '\r' || m.back() == '\n' || m.back() == ' ')) m.pop_back();
                    if (m == "overwrite" || m == "pressure") spike.mode = m;
                }
            }
            if (spike.demux.open(appDir + "/fixture.mkv", err)) {
                if (const auto* v = spike.demux.findStream(player::StreamKind::Video)) {
                    const bool conv = spike.converter.open(v->codecName, v->extradata);
                    std::cout << "silo: annexb converter " << (conv ? "on" : "off") << " for " << v->codecName << std::endl;
                }
                spike.active = true;
                spike.pipe = player::makeStarfishPipeline();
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
            if (spike.pipe) s.player = player::pipelineStatsJson(spike.pipe->stats());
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
        server.setKeyHandler([](const std::string& key) {
            std::cerr << "silo: input key " << key << std::endl;
        });
        if (!server.start(cfg))
            std::cout << "silo: debug server not started (no flag/token; frame loop continues)" << std::endl;
    }
    std::cout << "silo: hello frame loop starting" << std::endl;
    for (;;) {
        surface.drawFrame();
        server.serviceScreenshot(); // EGL-affine capture for /screenshot
        surface.dispatchEvents(16);
#ifdef SILO_HAVE_FFMPEG
        if (spike.active) {
            auto fail = [&](const std::string& why) {
                spike.stage = 4;
                spike.error = why;
                std::cerr << "silo-spike: FAILED stage=" << spike.stage << " " << why << std::endl;
                server.logLine("spike-failed: " + why);
            };
            if (spike.stage == 0) { // wait for exported window id
                spike.waitMs += 16;
                if (surface.exportedReady()) {
                    const auto* v = spike.demux.findStream(player::StreamKind::Video);
                    const auto* a = spike.demux.findStream(player::StreamKind::Audio);
                    player::LoadSpec spec;
                    spec.windowId = surface.exportedWindowId();
                    spec.videoCodec = v ? player::pipelineCodecName(v->codecName) : "";
                    spec.width = v ? v->width : 0;
                    spec.height = v ? v->height : 0;
                    spec.audioCodec = a ? player::pipelineCodecName(a->codecName) : "";
                    spec.needAudio = a != nullptr && !spec.audioCodec.empty();
                    if (spec.videoCodec.empty()) {
                        fail("unsupported/no video codec");
                    } else {
                        std::string err;
                        if (spike.pipe->load(spec, err)) {
                            spike.stage = 1;
                            server.logLine("spike: load sent window=" + spec.windowId);
                        } else {
                            fail("load: " + err);
                        }
                    }
                } else if (spike.waitMs > 5000) {
                    fail("timeout waiting for exported window id");
                }
            } else if (spike.stage == 1) { // feed
                const auto st = spike.pipe->stats();
                if (spike.mode != "pressure") {
                    spike.videoQ.setPresentationPtsNs(st.presentationPtsNs, st.frameReady > 0);
                    spike.audioQ.setPresentationPtsNs(st.presentationPtsNs, st.frameReady > 0);
                }
                // Fill queues from demux until full/EOF (bounded).
                while (!spike.demux.eof()) {
                    player::Packet pkt;
                    if (!spike.demux.readNext(pkt)) break;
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
                        continue;
                    }
                    player::PacketQueue& q = pkt.kind == player::StreamKind::Video ? spike.videoQ : spike.audioQ;
                    if (q.push(std::move(pkt)) != player::PushResult::Ok) break;
                }
                auto tryFeed = [&](player::PacketQueue& q) {
                    const player::Packet* head = q.head();
                    if (!head) return;
                    const auto r = spike.pipe->feed(*head);
                    if (r == player::FeedResult::Ok) {
                        if (spike.mode == "overwrite" && head->data) {
                            // Lifetime experiment: destroy the submitted
                            // bytes right after Ok (simulates immediate
                            // buffer reuse). Retained mode never does this.
                            std::memset(const_cast<char*>(head->data->data()), 0xFF, head->data->size());
                            spike.overwritten++;
                        }
                        q.popAccepted();
                    } else if (r == player::FeedResult::BufferFull) {
                        spike.bufferFullRetries++;
                    } else if (r == player::FeedResult::Error) {
                        fail("feed error");
                    }
                    // BufferFull: retain head, retry next loop iteration.
                };
                if (spike.stage == 1 && spike.mode == "pressure") {
                    // Drain as fast as the pipeline accepts; count refusals.
                    for (int i = 0; i < 64 && spike.stage == 1 && (spike.videoQ.head() || spike.audioQ.head()); ++i) {
                        const uint64_t before = spike.bufferFullRetries;
                        tryFeed(spike.videoQ);
                        if (spike.stage == 1) tryFeed(spike.audioQ);
                        if (spike.bufferFullRetries > before) break;
                    }
                } else {
                    if (spike.stage == 1) tryFeed(spike.videoQ);
                    if (spike.stage == 1) tryFeed(spike.audioQ);
                }
                if (spike.stage == 1 && spike.demux.eof() && spike.videoQ.empty() && spike.audioQ.empty()) {
                    spike.stage = 2;
                    server.logLine("spike: all packets accepted, draining mode=" + spike.mode + " overwritten=" + std::to_string(spike.overwritten) + " bufferFullRetries=" + std::to_string(spike.bufferFullRetries));
                }
            } else if (spike.stage == 2) { // drain then EOS/unload
                spike.drainMs += 16;
                const auto st = spike.pipe->stats();
                if (!spike.eosSent && st.frameReady > 0 && spike.drainMs > 1000) {
                    spike.pipe->pushEos();
                    spike.eosSent = true;
                    server.logLine("spike: eos sent");
                }
                if (spike.eosSent && spike.drainMs > 2500) {
                    std::string err;
                    spike.pipe->unload(1500, err);
                    spike.stage = 3;
                    server.logLine("spike: done frameReady=" + std::to_string(spike.pipe->stats().frameReady));
                    std::cout << "silo-spike: done" << std::endl;
                } else if (spike.drainMs > 8000) {
                    fail("drain timeout");
                }
            }
        }
#endif
    }
#endif
    return 0;
}
