#include <chrono>
#include <cctype>
#include <cstdlib>
#include <unistd.h>
#include <filesystem>
#include <cstring>
#include <fstream>
#include <iterator>
#include <array>
#include <vector>
#include <algorithm>
#include <memory>
#include <deque>
#include <mutex>
#include <optional>
#include <iostream>
#include <string>

#include "version.hpp"
#include "platform/debug_server.hpp"
#include "platform/crash_handler.hpp"
#include "platform/diagnostics.hpp"
#include "platform/playback_evidence.hpp"
#include "platform/headless_shell.hpp"
#include "platform/qa_launch.hpp"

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

#include "ether/catalog.hpp"
#include "ether/session.hpp"
#include "platform/application.hpp"
#include "platform/debug_server.hpp"
#include "platform/frame_metrics.hpp"
#include "platform/playback_evidence.hpp"
#include "platform/platform_close.hpp"
#include "platform/shell_runtime.hpp"
#include "platform/surface.hpp"
#include "ui/shell_paint.hpp"
#include "ui/text_engine.hpp"
#include "ui/display_store.hpp"
#include "ui/theme.hpp"
#ifdef SILO_HAVE_FFMPEG
#include "media/library_store.hpp"
#include "media/redact.hpp"
#include "media/state_directory.hpp"
#include "media/state_worker.hpp"
#include "media/player_session.hpp"
#include "player/artifact_hash.hpp"
#include "player/bitstream.hpp"
#include "player/demuxer.hpp"
#include "player/earc_audio_webos.hpp"
#include "player/load_payload.hpp"
#include "player/audio_transcode.hpp"
#include "player/packet_queue.hpp"
#include "player/media_io_worker.hpp"
#include "player/pipeline_adapter.hpp"
#include "player/subtitle_decoder.hpp"
#endif
#endif

#ifdef TARGET_WEBOS
namespace {
// Client identity defaults for the Ether settings document. The owner enters
// only the server URL and bearer token; the rest travels with each request.
ether::EtherSettings defaultEtherSettings() {
    ether::EtherSettings settings;
    settings.clientName = "silo-webos-native";
    settings.clientVersion = SILO_VERSION;
    settings.deviceId = "silo-webos-native-tv";
    settings.deviceName = "webOS TV";
    settings.devicePlatform = "webos";
    settings.language = "en-US";
    return settings;
}

// Adaptive transport override (default Auto). Single is exposed through
// options/config and published in run/io evidence and diagnostics.
player::TransportMode configuredTransportMode() {
    const char* raw = std::getenv("SILO_PARALLEL_READ");
    if (!raw || !*raw) raw = std::getenv("SILO_TRANSPORT_MODE");
    if (raw) {
        std::string value(raw);
        for (char& c : value)
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (value == "single" || value == "1" || value == "off")
            return player::TransportMode::Single;
    }
    return player::TransportMode::Auto;
}

// The recorder keeps a source CATEGORY, never a link: what kind of source this
// is, in the vocabulary the media resolver already uses.
platform::SourceCategory sourceCategoryOf(media::SourceType type) {
    switch (type) {
        case media::SourceType::LocalFile: return platform::SourceCategory::LocalFile;
        case media::SourceType::Http: return platform::SourceCategory::Http;
        case media::SourceType::Ether: return platform::SourceCategory::Ether;
        case media::SourceType::Unknown: return platform::SourceCategory::Unknown;
    }
    return platform::SourceCategory::Unknown;
}

// Kodi SetupAudio (:850-947) codec-specific options for the EFFECTIVE wire
// codec of one stream (see player::audioOptInfoJson).
std::string audioOptInfo(const player::StreamInfo& a, const std::string& wireCodec) {
    return player::audioOptInfoJson(wireCodec, a.channels, a.sampleRate, a.profile,
                                    !a.extradata.empty());
}

// One effective audio route: DTS profile variants are kept for native DTS,
// software output forces AC3, and the options describe the resulting wire
// codec (never the source). Load, late attach and switch all use this.
player::AudioRoute effectiveAudioRoute(const player::StreamInfo& a,
                                       const std::string& softwareWireCodec = {}) {
    std::string wire = softwareWireCodec.empty() ? player::pipelineCodecName(a.codecName)
                                                 : softwareWireCodec;
    if (softwareWireCodec.empty() && wire == "DTS") { // Kodi :900-916 variants
#ifdef AV_PROFILE_DTS_HD_MA_X
        if (a.profile == AV_PROFILE_DTS_HD_MA_X || a.profile == AV_PROFILE_DTS_HD_MA_X_IMAX)
            wire = "DTSX";
#endif
#ifdef AV_PROFILE_DTS_ES
        if (a.profile == AV_PROFILE_DTS_ES) wire = "DTSE";
#endif
    }
    player::AudioRoute route =
        player::makeAudioRoute(a.index, a.codecName, audioOptInfo(a, wire), softwareWireCodec);
    route.wireCodec = wire; // makeAudioRoute knows the source, not the profile variant
    return route;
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
    return effectiveAudioRoute(a);
}

// SHA-256 of a file in bounded blocks; empty when it cannot be read.
std::string hashFile(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return {};
    player::Sha256 hash;
    std::array<char, 1 << 20> block;
    while (in) {
        in.read(block.data(), static_cast<std::streamsize>(block.size()));
        const std::streamsize n = in.gcount();
        if (n > 0) hash.update(block.data(), static_cast<size_t>(n));
    }
    return player::Sha256::hex(hash.finish());
}

// The RUNNING executable, not whatever the runner believes it staged.
// /proc/self/exe is opened directly: resolving the symlink first races a
// replacement and cannot read a deleted (still running) image.
std::string hashRunningExecutable() { return hashFile("/proc/self/exe"); }
} // namespace
#endif

int main(int argc, char** argv) {
    // Boot identity first: every later event is stamped after this one, so a
    // trace always says which build produced it.
    {
        std::int64_t avVersion = 0;
        std::int64_t assVersion = 0;
#ifdef SILO_HAVE_FFMPEG
        avVersion = avformat_version();
#endif
#ifdef SILO_HAVE_LIBASS
        assVersion = ass_library_version();
#endif
        SILO_EVENT(platform::EventCode::AppBoot, {.a = avVersion, .b = assVersion});
    }
    // Which mode this process is: a spike harness and a production launch must
    // never be mistaken for one another in a report.
    platform::recorder().setMode(
        (argc > 1 && std::string(argv[1]) == "--headless") ? "headless" : "production");
#ifndef TARGET_WEBOS
    if (argc > 1 && std::string(argv[1]) == "--headless") {
        // Host shell: same runtime + debug API as the device, no GPU/TV.
        const char* dirEnv = std::getenv("SILO_DEBUG_DIR");
        const std::string dir = (dirEnv && *dirEnv) ? dirEnv : ".";
        uint16_t port = 1997;
        if (const char* portEnv = std::getenv("SILO_DEBUG_PORT"))
            port = static_cast<uint16_t>(std::atoi(portEnv)); // 0 = ephemeral
        const debugapi::Config cfg = debugapi::loadConfig(
            dir + "/debugapi.enabled", dir + "/debugapi.token", dir + "/debugapi.lan", port);
        return platform::runHeadlessShell(cfg);
    }
#endif
#ifdef TARGET_WEBOS
    player::initEarcCapabilities();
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
    platform::PlatformClose platformClose;
    platform::Surface surface;
    // Native Close/fatal display loss only record the one-way request here;
    // the blocking/bounded teardown runs later on the frame thread.
    surface.setCloseHandler([&platformClose] {
        platformClose.requestClose(platform::CloseReason::NativeClose);
    });
    surface.setFatalDisplayHandler([&platformClose] {
        platformClose.requestClose(platform::CloseReason::FatalDisplayLoss);
    });
    if (!surface.init(text)) {
        SILO_EVENT(platform::EventCode::AppSurfaceFailed, {.level = platform::Level::Fatal});
        std::cerr << "silo: surface init failed" << std::endl;
        surface.close(); // deterministic partial-init cleanup (idempotent)
        return 1;
    }
    // The exported plane is the panel fact the runtime actually got.
    SILO_EVENT(platform::EventCode::AppSurfaceReady,
               {.a = surface.width(), .b = surface.height()});

    const char* dirEnv = std::getenv("SILO_DEBUG_DIR");
    const std::string appDir = (dirEnv && *dirEnv)
                                   ? dirEnv
                                   : "/media/developer/apps/usr/palm/applications/dev.ether.silowebos.native";

    // Production typography: one FreeType face loaded from the app bundle and
    // rasterized into the shared glyph atlas the GLES painter samples. A font
    // that cannot be loaded keeps the baked bitmap font, and /state publishes
    // that fallback with its reason instead of substituting it silently.
    ui::TextEngine textEngine;
    textEngine.setPixelSize(ui::theme::kTextBody);
    const bool fontLoaded =
        textEngine.setFontFamilyInSearchPath({appDir + "/fonts", appDir}) ||
        textEngine.setFontInSearchPath("DejaVuSans.ttf", {appDir, appDir + "/fonts"});
    // The text backend is a fact the UI depends on; a fallback is a warning.
    if (fontLoaded)
        SILO_EVENT(platform::EventCode::AppFontLoaded);
    else
        SILO_EVENT(platform::EventCode::AppFontFallback, {.level = platform::Level::Warn});
    surface.setGlyphSource(fontLoaded ? &textEngine.atlas() : nullptr);

    // QA staging dir: the installed app dir can be root-owned, so QA fixtures
    // and files land in a per-uid /tmp dir instead. The QA gate itself stays
    // in appDir, so only a deliberate QA install can turn the spike harness
    // on. Production keeps its staging dir private (0700).
    const char* qaEnv = std::getenv("SILO_QA");
    const platform::LaunchDecision launch =
        platform::decideLaunch(appDir, qaEnv ? qaEnv : "");
    if (!launch.refusal.empty()) std::cerr << "silo: " << launch.refusal << std::endl;
    const bool qaGate = launch.mode == platform::LaunchMode::Qa;
    std::string spikeDir = launch.stagingDir;
    {
        std::error_code ec;
        if (spikeDir != appDir) {
            std::filesystem::create_directories(spikeDir, ec);
            // QA only: the dev-mode shell runs as a different uid and must be
            // able to stage media. Never widen permissions in production.
            std::filesystem::permissions(
                spikeDir,
                qaGate ? std::filesystem::perms::all
                       : (std::filesystem::perms::owner_all |
                          std::filesystem::perms::group_read |
                          std::filesystem::perms::others_read),
                std::filesystem::perm_options::replace, ec);
        }
    }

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
        // Staged/launch identity (SILO_RUN_ID and the artifact hashes the
        // runner computed for what it staged) plus the independently hashed
        // device artifacts. Empty means unavailable.
        std::string runId;
        std::string stagedBinarySha256;
        std::string stagedFixtureSha256;
        std::string observedBinarySha256;
        std::string observedFixtureSha256;
        uint64_t bufferFullRetries = 0;
        uint64_t overwritten = 0;
        bool eosSent = false;
        // Monotonic stage/drain deadlines (no synthetic +=16 timers).
        std::chrono::steady_clock::time_point stageAt = std::chrono::steady_clock::now();
        std::chrono::steady_clock::time_point eosRequestedAt;
        int nextWaitMs = 16;    // scheduler wake deadline for the UI dispatch
        player::FeedScheduler sched;
        // Progress watchdog (stage 1) -> drain/EOS policy (stage 2): the
        // handoff is one production unit so the host suite drives the same
        // transition. Stage 1 has an absolute first-frame deadline, a
        // time-bounded preroll escape and a no-progress failure; the drain
        // stage releases the watchdog and owns the EOS timeout.
        player::DrainHandoff handoff;
        // Schema support: run/clock/timing facts sampled on the frame thread.
        std::chrono::steady_clock::time_point startedAt = std::chrono::steady_clock::now();
        std::chrono::steady_clock::time_point loopStartedAt = std::chrono::steady_clock::now();
        uint64_t snapshotSeq = 0;
        uint64_t sampledFrameReady = 0;
        std::chrono::steady_clock::time_point lastFrameAt = std::chrono::steady_clock::now();
        // Lead sampled before each pump: presentation advances between accepted
        // packets, so the scheduler's per-accept minimum alone misses it.
        struct SampledLead {
            int64_t minNs = 0;
            bool has = false;
        };
        SampledLead videoLead, audioLead;
        // Terminal render/swap measurements, frozen when the run ends so idle
        // rendering cannot overwrite the evidence.
        platform::RollingTiming::Snapshot frozenRender, frozenSwap;
        bool timingFrozen = false;
        struct TimingAcc {
            uint64_t n = 0;
            int64_t totalNs = 0;
            int64_t maxNs = 0;
            void add(int64_t ns) {
                ++n;
                totalNs += ns;
                if (ns > maxNs) maxNs = ns;
            }
        };
        TimingAcc demuxTiming, feedTiming, loopTiming;
        // A presentation sample is only fresh once a frame arrives after the
        // seek: the pipeline keeps the pre-seek PTS until the next FRAMEREADY.
        uint64_t seekFrameBase = 0;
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
        uint64_t switchAcceptedBase = 0; // audioQ accepted count at the switch
        player::SwitchReprimeWindow switchWindow; // target-audio acceptance window
        bool switchNoTargetLogged = false;
        std::atomic<bool> seek2Done{false};
        std::atomic<bool> seekDone{false};
        std::atomic<bool> seekOk{false};
        // Seek-1 and seek-2 landings are observed in different segments and
        // latched when proven: recomputing seek 1 from the seek-2 PTS blocked
        // a valid 333 ms second landing until 1 s (and could time out).
        player::SeekLanding seekLanding;
        uint64_t framesAtSeek = 0;
        std::atomic<bool> switchOk{false};
        std::atomic<bool> lateAudioOk{false};
        int lateAudioAttempts = 0;
        player::Packet pendingPkt;   // queue-rejected packet, retried next loop
        bool hasPendingPkt = false;
        int videoIndex = -1;         // only this video track is fed
        bool dvOff = false;          // spike.dvoff: explicit base-layer route
        std::deque<player::Packet> pendingTranscoded; // rejected transcode suffix
        bool eosBlocked = false;
        std::chrono::steady_clock::time_point eosBlockedAt;
        int audioIndex = -1;        // only this audio track is read/fed
        player::AudioRoute audioRoute;
        int secondAudioIndex = -1;  // switch-mode target
        std::atomic<bool> hdrApplied{false};
        int64_t seekLogTargetNs = -1; // main-thread: log first post-seek video pkt
        int videoTransfer = -1;
    } spike;
    {
        // Staged identity descriptor, read ONCE at startup: the runner stages
        // spike.identity.json as {runId, binarySha256, fixtureSha256} for the
        // exact artifacts it placed in the app dir. The launch environment is
        // only a fallback for fields the descriptor does not carry (older
        // runners transport them via SILO_LAUNCH_ENV_FILE).
        const auto launchIdentity = [](const char* name) {
            const char* value = std::getenv(name);
            return value && *value ? std::string(value) : std::string();
        };
        player::RunIdentity staged;
        std::ifstream in;
        if (qaGate) in.open(launch.identityPath, std::ios::binary);
        if (in) {
            const std::string text((std::istreambuf_iterator<char>(in)),
                                   std::istreambuf_iterator<char>());
            if (!player::parseRunIdentity(text, staged))
                std::cerr << "silo: spike.identity.json is not a JSON object; ignoring" << std::endl;
        }
        spike.runId = !staged.runId.empty() ? staged.runId : launchIdentity("SILO_RUN_ID");
        spike.stagedBinarySha256 = !staged.binaryStagedSha256.empty()
                                       ? staged.binaryStagedSha256
                                       : launchIdentity("SILO_BINARY_SHA256");
        spike.stagedFixtureSha256 = !staged.fixtureStagedSha256.empty()
                                        ? staged.fixtureStagedSha256
                                        : launchIdentity("SILO_FIXTURE_SHA256");
    }
    // Frame-budget run identity: the staged run id when present, otherwise the
    // per-boot id, so GET /frame-budget?run=<id> can address this launch.
    platform::frameMetrics().startRun(
        !spike.runId.empty() ? spike.runId.c_str() : platform::recorder().bootId());
#ifdef SILO_HAVE_FFMPEG
    {
        // Staged scenario: decided only behind the trusted gate (a production
        // launch keeps "retain" and stays inactive). "range" opens spike.url
        // via range AVIO and needs no fixture file.
        spike.mode = launch.scenario;
        const std::string& rangeUrl = launch.rangeUrl;
        const std::string fixturePath = launch.fixturePath;
        const bool enabled = qaGate;
        if (enabled) {
            std::string err;
            const bool opened = spike.mode == "range"
                                    ? spike.demux.openUrl(rangeUrl, err)
                                    : spike.demux.open(fixturePath, err);
            if (opened) {
                // Independent identity: hash what actually runs and what was
                // actually opened on the device (the exact path handed to the
                // demuxer), then compare with the staged expectations. Range
                // mode opens a URL, so its fixture bytes are not observable
                // here and stay null.
                spike.observedBinarySha256 = hashRunningExecutable();
                if (spike.mode != "range")
                    spike.observedFixtureSha256 = spike.demux.sourceSha256();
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
                        spike.dvOff = std::filesystem::exists(spikeDir + "/spike.dvoff", dec);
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
                    std::ifstream assFile(spikeDir + "/spike.ass");
                if (!assFile) assFile.open(appDir + "/spike.ass");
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
                // A spike run and a production run must never be confused for
                // one another in a report.
                platform::recorder().setMode("spike");
                spike.pipe = player::makeStarfishPipeline();
                spike.stageAt = std::chrono::steady_clock::now();
                std::cout << "silo: spike mode on (" << spike.mode << "), fixture opened" << std::endl;
            } else {
                std::cout << "silo: spike fixture open failed: " << err << std::endl;
            }
        }
    }
#endif

    // Route selection (M2): an explicit spike (spike.enabled + fixture)
    // keeps the legacy hello/spike route; a normal launch is the shell.
    // Durable application state lives in a verified private directory. With no
    // verified directory the app runs session-only and says so, instead of
    // quietly writing into the shared QA staging dir.
    const media::StateDirectory stateDir = media::resolveStateDirectory();
    if (stateDir.durable) {
        platform::crash::install(stateDir.path + "/last_crash.log", silo::version());
        platform::crash::beginSession();
    } else {
        platform::crash::install({}, silo::version());
    }
    // Local appearance presets live in their own small versioned sidecar. Load
    // them before the first screen is built so Large/High/Reduced Motion apply
    // from the first painted frame; a corrupt file only falls back to defaults
    // and never blocks the library/preferences/Ether stores.
    const std::string displaySettingsPath =
        stateDir.durable ? stateDir.path + "/" + ui::display_store::kFileName : std::string();
    if (!displaySettingsPath.empty()) {
        const ui::display_store::Loaded display = ui::display_store::load(displaySettingsPath);
        ui::theme::setDisplaySettings(display.settings);
        if (!display.ok) std::cerr << "silo: display settings not loaded" << std::endl;
    }
    // Durable or session-only, and whether the directory was verified. The path
    // itself stays out of the recorder (privacy: it names an account's storage).
    SILO_EVENT(platform::EventCode::StateDirResolved,
               {.a = stateDir.durable ? 1 : 0, .b = stateDir.error.empty() ? 1 : 0});
    // Collapse the resolution reason to origin labels + the last phrase, so a
    // device can answer "why session-only?" without exposing an account path.
    const auto collapseReason = [](const std::string& raw, std::size_t budget) {
        std::string out;
        std::size_t at = 0;
        while (at < raw.size() && out.size() < budget) {
            const std::size_t next = raw.find(';', at);
            std::string part = raw.substr(at, next == std::string::npos
                                                 ? std::string::npos : next - at);
            const std::size_t colon = part.find(": ");
            if (colon != std::string::npos) {
                const std::string head = part.substr(0, colon);
                // Keep the errno phrase (the last "x: y" part), never a path.
                std::string tail = part.substr(colon + 2);
                const std::size_t lastColon = tail.rfind(": ");
                if (lastColon != std::string::npos) tail = tail.substr(lastColon + 2);
                if (tail.size() > 48) tail = tail.substr(0, 48);
                part = head + ": " + tail;
            }
            if (!out.empty()) out.append(" | ");
            out.append(part);
            if (next == std::string::npos) break;
            at = next + 1;
        }
        return out.empty() ? std::string("unknown") : out;
    };
    const auto storeReason = [&collapseReason](const media::StateDirectory& dir) {
        return dir.durable ? std::string("durable") : collapseReason(dir.error, 180);
    };
    // The candidate probe creates directories and writes a probe file, so it
    // runs once here; /state republishes this bounded list from memory.
    std::vector<std::string> stateCandidates;
    for (const media::StateDirectoryAttempt& a : media::probeStateDirectoryCandidates())
        stateCandidates.push_back(a.id + (a.durable ? ": ok" : ": " + collapseReason(a.reason, 80)));
    media::StateWorker stateWorker(stateDir);
    const std::string sourcesPath =
        stateDir.durable ? stateDir.path + "/" + media::StateWorker::kSourcesFile : std::string();
    std::unique_ptr<platform::ShellRuntime> shellRuntime;
    // Non-owning handle kept valid across std::move(shellRuntime) into
    // application; cleared right before application.reset() on close.
    platform::ShellRuntime* liveShell = nullptr;
#ifdef TARGET_WEBOS
    if (!spike.active)
        // Open the real Sources route even when no durable directory could be
        // verified: the list works for this session and the UI says so.
        shellRuntime = std::make_unique<platform::ShellRuntime>(
            std::chrono::steady_clock::now(), sourcesPath, /*enableSources=*/true);
    liveShell = shellRuntime.get();
    if (shellRuntime) shellRuntime->setAutoLiveVersions(true);
    // Frame-owned application service (X2): owns the shell route, the one
    // command FIFO for physical and debug input, the pending-open lifecycle and
    // the player's input and transport. Created below, once its playback
    // binding exists.
    std::unique_ptr<platform::Application> application;
    // Ether connection from the verified state directory. The token is stored
    // 0600 by the atomic state store, never logged, and redacted from every
    // snapshot the catalogue publishes. A missing/corrupt file leaves Ether
    // unconfigured while manual links keep working.
    ether::EtherSettings etherSettings = defaultEtherSettings();
    const std::string etherSettingsPath =
        stateDir.durable ? stateDir.path + "/ether.json" : std::string();
    if (!etherSettingsPath.empty()) {
        const ether::SettingsLoad loaded =
            ether::loadSettingsFile(etherSettingsPath, etherSettings);
        if (loaded.ok) {
            etherSettings = loaded.settings;
        } else {
            std::cerr << "silo: ether settings not loaded" << std::endl;
        }
    }
    // Live direct-play renewal bridge: the RangeAvio prefetch thread posts one
    // single-flight request per (attempt, oldGrantGeneration); the frame loop
    // forwards it to the grant service and delivers the candidate/failure back
    // through the same shared control the owning reader owns on its worker.
    struct GrantRenewalAsk {
        uint64_t attempt = 0;
        uint64_t oldGeneration = 0;
        media::DirectPlayBinding binding;
    };
    std::mutex grantRenewalMutex;
    std::deque<GrantRenewalAsk> grantRenewalAsks;
    std::shared_ptr<player::RangeAvio::DirectPlayTransportControl> activeGrantControl;
    uint64_t activeGrantAttemptId = 0;
    if (shellRuntime) {
        // Settings persistence runs on the bounded off-frame atomic writer: the
        // frame thread only enqueues and shows pending/failure status. Profile
        // scope moves only after a successful application.
        shellRuntime->setEtherSettingsPersistence(etherSettingsPath);
        shellRuntime->setDisplaySettingsPersistence(displaySettingsPath);
        if (stateDir.durable) {
            shellRuntime->setArtworkCacheDirectory(stateDir.path + "/artwork");
        }
        shellRuntime->setEtherRenewalResultSink(
            [&](uint64_t attempt, uint64_t oldGeneration,
                const media::DirectPlayBinding* renewed, const std::string& reasonCode,
                const std::string& detail) {
                std::shared_ptr<player::RangeAvio::DirectPlayTransportControl> control;
                {
                    std::lock_guard<std::mutex> lock(grantRenewalMutex);
                    if (attempt != activeGrantAttemptId) return;
                    control = activeGrantControl;
                }
                if (!control) return;
                if (renewed != nullptr) {
                    player::RangeAvio::GrantExpectations expectations =
                        player::grantExpectationsFromBinding(*renewed, attempt, control);
                    expectations.grantGeneration = renewed->grantGeneration;
                    control->submitGrantRotation(attempt, oldGeneration, expectations);
                } else {
                    control->submitRenewalFailure(attempt, oldGeneration, reasonCode, detail);
                }
            });
        shellRuntime->setEtherSettingsSink(
            [&application](const ether::EtherSettings& settings) {
                if (application)
                    application->setProfileScope(ether::catalogueScopeFor(settings).key());
            });
        ether::EtherSession etherSession(
            [](const ether::HttpRequest& request) {
                return ether::perform(request, ether::HttpLimits{}, request.cancel);
            },
            etherSettings);
        if (!stateDir.path.empty())
            shellRuntime->setEtherHomeCachePath(stateDir.path + "/home_cache.json");
        shellRuntime->setEtherSession(std::move(etherSession));
    }
    // Automatic background upload of any previous crash or OOM/SIGKILL report
    // to Ether (POST /api/v2/client-logs) so crash evidence is always available
    // server-side on the next launch without needing TV debug port access.
    std::jthread crashUploadThread;
    if (platform::crash::hasPendingUpload()) {
        const auto uploadSettings = etherSettings;
        const auto check = ether::checkSettings(uploadSettings);
        if (check.ok && !uploadSettings.token.empty()) {
            const std::string payload = platform::crash::pendingUploadPayload();
            if (!payload.empty()) {
                crashUploadThread = std::jthread(
                    [url = check.normalizedBaseUrl + "/api/v2/client-logs",
                     settings = uploadSettings, bodyText = payload](std::stop_token stop) {
                        try {
                            ether::HttpRequest req;
                            req.method = "POST";
                            req.url = url;
                            req.identity.bearerToken = settings.token;
                            req.identity.client = "silo-webos";
                            req.identity.clientVersion = std::string(silo::version());
                            req.identity.deviceId = settings.deviceId;
                            req.identity.devicePlatform = "webos";
                            req.identity.profileId = settings.profileId;
                            req.extraHeaders["Content-Type"] = "application/json";
                            const bool isUnclean =
                                bodyText.find("unclean_exit_sigkill_or_oom") != std::string::npos;
                            req.body = nlohmann::json{{"kind", isUnclean ? "unclean-exit" : "crash"},
                                                      {"version", std::string(silo::version())},
                                                      {"report", bodyText}}
                                           .dump();
                            req.cancel = stop;
                            ether::HttpLimits lim;
                            lim.connectTimeoutSeconds = 5;
                            lim.timeoutSeconds = 12;
                            const ether::HttpResponse resp = ether::perform(req, lim, stop);
                            if (resp.ok() && resp.status >= 200 && resp.status < 300) {
                                platform::crash::markUploaded();
                                std::fprintf(stderr, "silo: uploaded previous crash report to Ether\n");
                            }
                        } catch (...) {
                            // Never let background log upload throw across thread boundary.
                        }
                    });
            }
        }
    }
    // One direct-play attempt at a time. The session drives demux -> feed on
    // the frame thread; the UI below it is the Sources screen.
    std::unique_ptr<media::PlayerSession> session;
    // The attempt's own refusal text, retained after the session is torn down:
    // the application polls the outcome on a later frame, and "no probing
    // attempt" is not why nothing played.
    std::string probeRefusal;
    // The only media I/O owner: one thread, one demuxer, per attempt.
    const player::TransportMode configuredMode = configuredTransportMode();
    player::MediaIoWorker::Config mediaIoConfig;
    mediaIoConfig.limits.maxPackets = 1024;
    mediaIoConfig.limits.maxBytes = 32u * 1024u * 1024u;
    mediaIoConfig.transport.mode = configuredMode;
    // 12 x 2 MiB = 24 MiB prefetch ring so 90-120 Mbps 4K remuxes stay ahead.
    mediaIoConfig.transport.lookaheadWindows = 12;
    player::MediaIoWorker mediaIo(std::move(mediaIoConfig));
    std::string sessionUri;
    // Safe display title for the current attempt (Ether title from the
    // catalogue/pin; never an opaque binding label or generic "Ether direct play"
    // when a title is known).
    std::string attemptDisplayTitle;
    // Active grant-bound direct-play identity (private capabilities): never
    // logged, never put in /state or library records.
    std::optional<media::DirectPlayBinding> attemptDirectPlay;
    // The saved link the current attempt was opened from, by its opaque id: a
    // saved position belongs to a link, and two links can render identically.
    std::string attemptSourceId;
    // Last frame-thread state published to /state (frame thread only reads
    // and writes it; the server keeps its own immutable copy).
    platform::PlaybackEvidence evidence;
    std::string sessionPlayerJson = "{}";
    // The last position a checkpoint committed for this attempt: a checkpoint
    // is 15 s of VERIFIED advancing playback, never elapsed wall time.
    int64_t lastCheckpointPositionNs = 0;
    // Close-path checkpoint dedupe: only the last verified position of an
    // attempt is written once during shutdown, never an unverified value.
    std::string lastClosePersistedIdentity;
    int64_t lastClosePersistedPositionNs = -1;
    // True while the frame loop is draining teardown for PlatformClose: normal
    // per-attempt completion persistence is skipped (close persisted only the
    // last verified checkpoint before starting the bounded wait).
    bool closingDrain = false;
    std::atomic<bool> callbacksFenced{false};
    // Resume evidence for a transport resume: the genuine PLAYING callback count
    // this attempt baselined before its Play, and whether the resumed transport
    // is still unobserved.
    std::optional<uint64_t> resumeCallbackBase;
    bool resumePending = false;
    // Typed last facts retained for the application's terminal recovery: the
    // reason the attempt ended, the verified position Retry may resume from,
    // and the human-readable error. A fresh open replaces them.
    player::TerminalReason lastTerminalReason = player::TerminalReason::None;
    std::string lastTerminalError;
    std::optional<int64_t> lastVerifiedPositionNs;
    // One playback attempt identity per open, allocated here so a stale record
    // can never answer for a newer attempt (the session and the media worker
    // both use exactly this id).
    uint64_t nextPlaybackAttempt = 1;
    // The attempt the frame thread is currently naming in its events (0 = none).
    std::uint64_t currentAttemptId = 0;
    // The session phase last observed for this attempt (-1 = none yet), so a
    // phase transition event names both sides of the change.
    std::optional<media::SessionPhase> lastSessionPhase;
    int64_t attemptStartedNs = -1;
    // Real per-frame samples for the evidence timing groups; a group with no
    // sample stays null. swap/demux/feed are not separable at this layer.
    platform::EvidenceDiagnostics evidenceDiag;
    evidenceDiag.transportMode = player::transportModeName(configuredMode);
    uint64_t evidenceSeq = 0;

    // In-memory mirror of the committed library, refreshed from worker results
    // on the frame thread; resume decisions read only this snapshot.
    std::shared_ptr<const media::LibraryStore> library;
    // The last pointer handed to the application: an unchanged snapshot is not
    // pushed again every frame.
    std::shared_ptr<const media::LibraryStore> appliedLibrary;
    uint64_t progressRevision = 0;
    stateWorker.load();
    // The attempt's one authoritative identity, captured at its probe and used
    // for lookup, checkpoint and completion alike, with what it is worth:
    // Verified (a strong validator or a local file's own identity), Uncertain
    // (locator and length only, which may offer an explicitly uncertain resume
    // and never retires one) or Unknown (nothing usable: no checkpoint at all).
    std::string attemptIdentity;
    media::IdentityStrength attemptIdentityStrength = media::IdentityStrength::Unknown;
    std::string attemptEtherWatchedId;
    // Drains committed state results without blocking this thread. The mirror
    // only ever moves to a state a result committed, so a checkpoint becomes
    // resumable on the frame after its write finished, and a failure is reported
    // instead of silently looking like a missing resume point.
    auto pumpState = [&] {
        while (auto result = stateWorker.poll()) {
            if (result->library) library = std::move(result->library);
            if (!result->error.empty() && result->outcome != media::StateOutcome::Applied &&
                result->outcome != media::StateOutcome::Ignored)
                SILO_EVENT(platform::EventCode::StateSourcesRejected,
                           {.level = platform::Level::Warn,
                            .a = static_cast<std::int64_t>(result->outcome)});
        }
    };
    // Persistence goes through the state worker: observed progress only, one
    // request per checkpoint, and the completion upserts the item so a first
    // play that ends before any checkpoint is still recorded.
    auto libraryFind = [&](const std::string& id) -> const media::LibraryEntry* {
        return library ? library->find(id) : nullptr;
    };
    // Writes one resume fact under the attempt's own identity: an unknown
    // identity has nothing durable to write, and the stored sourceUri is the
    // redacted delivery path so a signed URL never reaches the library file.
    // Progress is only ever written from a position the session qualified for
    // the current segment; a confirmed natural end (or verified progress at 95%
    // of a KNOWN duration) retires the point through the completion update. An
    // unknown duration retires only on that confirmed end.
    auto saveProgress = [&](const std::string& identity, media::IdentityStrength strength,
                            const media::SessionSnapshot& snap, bool naturalEnd,
                            const std::string& uri, const std::string& sourceId,
                            bool allowRetire, const std::string& titleOverride = {},
                            bool forceRefresh = false, bool forceRetire = false,
                            const player::ChapterNavigation* chapters = nullptr) {
        if (identity.empty() || (!forceRetire && strength == media::IdentityStrength::Unknown)) return;
        const std::string& id = identity;
        // A refill timeout is a failure: preserve the verified checkpoint but
        // never turn it into a watched update.
        const bool refillFailure =
            !naturalEnd && !forceRetire && snap.terminalReason == player::TerminalReason::RefillTimeout;
        const auto externalMarkers =
            liveShell ? liveShell->markersForPlayback() : std::vector<ether::SkipMarker>{};
        const auto effectiveEndNs = platform::Application::effectiveEndPositionNs(
            chapters, snap.durationNs, &externalMarkers);
        const bool retire =
            forceRetire ||
            (allowRetire && !refillFailure &&
             platform::Application::shouldRetireProgress(snap.positionNs, snap.durationNs,
                                                         naturalEnd, effectiveEndNs) &&
             (naturalEnd || (snap.hasPosition && snap.positionVerified)));
        if (!retire && !(snap.hasPosition && snap.positionVerified)) return;
        // A weak identity may offer a resume point but never retire one: it
        // cannot prove the viewer finished this resource. Explicit Next Episode
        // advancement is an explicit viewer retirement of the previous episode.
        if (retire && !forceRetire && strength != media::IdentityStrength::Verified) return;
        const auto nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::system_clock::now().time_since_epoch())
                               .count();
        ++progressRevision;
        if (retire) {
            media::CompletionUpdate update;
            update.id = id;
            // The viewer's label is stored with the entry; the transport value
            // stays a redacted delivery path.
            update.title = titleOverride.empty() ? media::displayTitle(uri) : titleOverride;
            update.sourceUri = media::redactUri(uri);
            update.sourceId = sourceId;
            update.identityStrength = strength;
            update.durationNs = snap.durationNs;
            update.revision = progressRevision;
            update.completedAtMs = nowMs;
            stateWorker.complete(std::move(update));
            // Server-side scrobble to Ether (POST /api/v2/watched/{id}).
            // Deduplicate per-attempt periodic retirement ticks during credits,
            // while still allowing an explicit playback-end refresh.
            if (liveShell) {
                if (const auto sel = media::parseDirectPlaySelector(id); sel.has_value()) {
                    if (attemptEtherWatchedId != sel->itemId || forceRefresh) {
                        attemptEtherWatchedId = sel->itemId;
                        liveShell->reportEtherWatched(sel->itemId);
                    }
                }
            }
        } else {
            media::ProgressUpdate update;
            update.id = id;
            update.title = titleOverride.empty() ? media::displayTitle(uri) : titleOverride;
            update.sourceUri = media::redactUri(uri);
            update.sourceId = sourceId;
            update.identityStrength = strength;
            update.positionNs = snap.positionNs;
            update.durationNs = snap.durationNs;
            update.revision = progressRevision;
            update.observedAtMs = nowMs;
            stateWorker.checkpoint(std::move(update));
            // Real-time server-side progress scrobble (PUT /api/v2/progress/{id}).
            if (liveShell && snap.positionNs >= 5'000'000'000LL) {
                if (const auto sel = media::parseDirectPlaySelector(id); sel.has_value()) {
                    liveShell->reportEtherProgress(
                        sel->itemId,
                        static_cast<double>(snap.positionNs) / 1'000'000'000.0,
                        snap.durationNs > 0
                            ? static_cast<double>(snap.durationNs) / 1'000'000'000.0
                            : 0.0,
                        false, forceRefresh);
                }
            }
        }
    };
    // force: a pause or a user stop is a checkpoint of its own; the periodic
    // one runs every 5 s of verified playback (forward or after a seek).
    auto persistProgress = [&](bool force) {
        if (!session) return;
        const media::SessionSnapshot snap = session->snapshot();
        if (!snap.hasPosition || !snap.positionVerified) return;
        if (!force && std::llabs(snap.positionNs - lastCheckpointPositionNs) < 5'000'000'000LL)
            return;
        lastCheckpointPositionNs = snap.positionNs;
        saveProgress(attemptIdentity, attemptIdentityStrength, snap, false, sessionUri,
                     attemptSourceId, true, attemptDisplayTitle, force, false,
                     session->chapters());
    };
    // Shutdown persistence: a verified checkpoint only, never a completion /
    // watched write. Deduplicated against the last close checkpoint so a
    // duplicate request or an already-committed position is not written twice.
    auto persistCloseCheckpoint = [&](const std::string& identity,
                                      media::IdentityStrength strength,
                                      const media::SessionSnapshot& snap,
                                      const std::string& uri, const std::string& sourceId,
                                      const std::string& titleOverride = {}) {
        if (identity.empty() || strength == media::IdentityStrength::Unknown) return;
        if (!snap.hasPosition || !snap.positionVerified) return;
        if (identity == lastClosePersistedIdentity &&
            snap.positionNs == lastClosePersistedPositionNs)
            return;
        lastClosePersistedIdentity = identity;
        lastClosePersistedPositionNs = snap.positionNs;
        const auto nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::system_clock::now().time_since_epoch())
                               .count();
        ++progressRevision;
        media::ProgressUpdate update;
        update.id = identity;
        update.title = titleOverride.empty() ? media::displayTitle(uri) : titleOverride;
        update.sourceUri = media::redactUri(uri);
        update.sourceId = sourceId;
        update.identityStrength = strength;
        update.positionNs = snap.positionNs;
        update.durationNs = snap.durationNs;
        update.revision = progressRevision;
        update.observedAtMs = nowMs;
        stateWorker.checkpoint(std::move(update));
        if (liveShell && snap.positionNs >= 5'000'000'000LL) {
            if (const auto sel = media::parseDirectPlaySelector(identity); sel.has_value()) {
                liveShell->reportEtherProgress(
                    sel->itemId,
                    static_cast<double>(snap.positionNs) / 1'000'000'000.0,
                    snap.durationNs > 0
                        ? static_cast<double>(snap.durationNs) / 1'000'000'000.0
                        : 0.0,
                    false, /*refresh=*/true);
            }
        }
    };

    // The per-attempt facts the evidence record is built from. Captured when the
    // attempt begins (and when its teardown starts), so a teardown that finishes
    // after another attempt began still publishes its own attempt's numbers.
    struct EvidenceContext {
        int64_t startedNs = -1;
        // What this attempt's resume identity was worth, published so a weak
        // identity is never recorded as a verified one.
        media::IdentityStrength identityStrength = media::IdentityStrength::Unknown;
        std::optional<uint64_t> resumeBase;
        bool resumePending = false;
        std::optional<player::AudioSelectionResult> audioSelection;
    };

    // Publishes this attempt's evidence in the typed v1 schema with the run's
    // real elapsed time, sequence and timing samples. Shared by the per-frame
    // path and the single terminal publication.
    auto publishEvidence = [&](const media::SessionSnapshot& snap,
                               const player::RoutePlan& route,
                               const player::PipelineStats& stats, int64_t nowNs,
                               const EvidenceContext& ctx) {
        evidenceDiag.mode = "production";
        evidenceDiag.exportedReady = surface.exportedReady();
        evidenceDiag.elapsedMs = ctx.startedNs < 0 ? -1 : (nowNs - ctx.startedNs) / 1000000;
        evidenceDiag.snapshotSeq = ++evidenceSeq;
        // Resume evidence is only ever what this attempt baselined and observed.
        evidenceDiag.resumeCallbackBase = ctx.resumeBase;
        evidenceDiag.resumePending =
            ctx.resumeBase ? std::optional<bool>(ctx.resumePending) : std::nullopt;
        evidenceDiag.identityStrength =
            ctx.identityStrength == media::IdentityStrength::Unknown
                ? std::nullopt
                : std::optional<media::IdentityStrength>(ctx.identityStrength);
        // The audio switch transaction as this attempt observed it; without one
        // the tracks group publishes nulls instead of an applied-looking state.
        evidenceDiag.audioSelection = ctx.audioSelection;
        // The typed hold group: only an attempt that reached the adapter (or a
        // typed hold) has measured hold facts; otherwise the group stays null.
        if (stats.loads > 0 || snap.holdReason != player::HoldReason::None) {
            evidenceDiag.hold =
                platform::playbackHoldFromSession(snap, nowNs);
        } else {
            evidenceDiag.hold.reset();
        }
        evidence.observe(snap, route, stats);
        sessionPlayerJson = evidence.json(evidenceDiag);
    };
    auto liveEvidenceContext = [&]() {
        EvidenceContext ctx;
        ctx.startedNs = attemptStartedNs;
        ctx.identityStrength = attemptIdentityStrength;
        ctx.resumeBase = resumeCallbackBase;
        ctx.resumePending = resumePending;
        if (session) ctx.audioSelection = session->audioSelection();
        return ctx;
    };

    // One attempt whose teardown is running on its own thread. The frame loop
    // owns this record, never the blocking work: the attempt is finalised on the
    // frame that observes its teardown complete, and the session is destroyed
    // then. Several may be outstanding at once (stop, then open another source).
    struct EndingAttempt {
        std::unique_ptr<media::PlayerSession> session;
        media::SessionOutcome reason = media::SessionOutcome::UserStop;
        std::string status;
        std::uint64_t attemptId = 0;
        std::string uri;
        std::string sourceId;
        std::string displayTitle;
        std::string identity;
        media::IdentityStrength identityStrength = media::IdentityStrength::Unknown;
        EvidenceContext evidence;
    };
    std::deque<EndingAttempt> ending;

    // The ONLY session teardown path, in two halves. This half starts it and
    // returns: nothing on the frame thread waits for the subtitle worker join,
    // the bounded media close or the pipeline unload, so Back stays responsive
    // while the link is stalled. The attempt's own thread owns all of that work.
    auto beginEndSession = [&](media::SessionOutcome reason, const std::string& status) {
        if (!session) return;
        EndingAttempt entry;
        entry.reason = reason;
        entry.status = status;
        entry.attemptId = currentAttemptId;
        entry.uri = sessionUri;
        entry.sourceId = attemptSourceId;
        entry.displayTitle = attemptDisplayTitle;
        entry.identity = attemptIdentity;
        entry.identityStrength = attemptIdentityStrength;
        entry.evidence.identityStrength = attemptIdentityStrength;
        entry.evidence.startedNs = attemptStartedNs;
        entry.evidence.resumeBase = resumeCallbackBase;
        entry.evidence.resumePending = resumePending;
        entry.evidence.audioSelection = session->audioSelection();
        SILO_EVENT(platform::EventCode::SessionStopStarted,
                   {.attempt = entry.attemptId, .a = static_cast<std::int64_t>(reason)});
        entry.session = std::move(session);
        entry.session->beginStop(reason);
        // The frame loop no longer ticks this attempt, so its transition into the
        // teardown is published here, where it happened.
        if (!lastSessionPhase || *lastSessionPhase != media::SessionPhase::Unloading) {
            SILO_EVENT(platform::EventCode::SessionPhaseChanged,
                       {.attempt = entry.attemptId,
                        .a = lastSessionPhase ? static_cast<std::int64_t>(*lastSessionPhase) : -1,
                        .b = static_cast<std::int64_t>(media::SessionPhase::Unloading)});
            lastSessionPhase = media::SessionPhase::Unloading;
        }
        ending.push_back(std::move(entry));
    };

    // The second half: adopt every attempt whose teardown completed. The span
    // reported is the one the teardown itself measured, across the frames it
    // ran on, and cleanup stays a separate fact from the playback outcome.
    auto pollEndSession = [&](int64_t nowNs) {
        for (auto it = ending.begin(); it != ending.end();) {
            if (!it->session->teardown().completed.load()) {
                ++it;
                continue;
            }
            std::string stopError;
            const bool stopped = it->session->finishStop(stopError);
            const std::int64_t stopUs = it->session->teardown().durationUs;
            // Read the terminal facts from the still-owned attempt: finishStop()
            // resolved the cleanup, and the adapter it owns keeps its final
            // counters (including UNLOADCOMPLETED) after the core is gone.
            const media::SessionSnapshot terminal = it->session->snapshot();
            const player::RoutePlan terminalRoute = it->session->route();
            const player::PipelineStats terminalStats = it->session->pipelineStats();
            const bool naturalEnd = it->reason == media::SessionOutcome::NaturalEnd;
            const bool nextEpisodeAdvance = it->status == "Next episode";
            // A teardown that did not happen must not retire the resume point.
            // During PlatformClose the last verified checkpoint was already
            // persisted before the bounded wait and only that checkpoint is
            // written (never a watched/completion write from the close path).
            // Explicitly advancing to the next episode retires the previous
            // episode so Continue Watching immediately advances on Ether.
            if (!closingDrain)
                saveProgress(it->identity, it->identityStrength, terminal,
                             naturalEnd && stopped,
                             it->uri, it->sourceId,
                             stopped && it->reason != media::SessionOutcome::Failed,
                             it->displayTitle, /*forceRefresh=*/true,
                             /*forceRetire=*/nextEpisodeAdvance && stopped,
                             it->session ? it->session->chapters() : nullptr);
            if (stopped) {
                SILO_EVENT(platform::EventCode::SessionStopCompleted,
                           {.attempt = it->attemptId,
                            .a = stopUs,
                            .b = stopError.empty() ? 1 : 0});
            } else {
                SILO_EVENT(platform::EventCode::SessionStopFailed,
                           {.level = platform::Level::Warn,
                            .attempt = it->attemptId,
                            .a = stopUs});
            }
            // The terminal outcome with the attempt it belongs to: the fact a
            // "why did it stop" report is answered from. Outcome and cleanup are
            // separate numbers, never merged into one verdict.
            platform::SessionOutcomeId outcome = platform::SessionOutcomeId::Failed;
            platform::Level level = platform::Level::Warn;
            switch (it->reason) {
                case media::SessionOutcome::NaturalEnd:
                    outcome = platform::SessionOutcomeId::NaturalEnd;
                    level = platform::Level::Info;
                    break;
                case media::SessionOutcome::Cancelled:
                    outcome = platform::SessionOutcomeId::Cancelled;
                    level = platform::Level::Info;
                    break;
                case media::SessionOutcome::UserStop:
                    outcome = platform::SessionOutcomeId::UserStop;
                    level = platform::Level::Info;
                    break;
                default: break;
            }
            SILO_EVENT(platform::EventCode::SessionTerminal,
                       {.level = level,
                        .attempt = it->attemptId,
                        .a = static_cast<std::int64_t>(outcome),
                        .b = terminal.terminalReason == player::TerminalReason::None
                                 ? 0
                                 : static_cast<std::int64_t>(terminal.terminalReason)});
            // The record belongs to this attempt: while a newer attempt owns the
            // player it publishes its own evidence, and this one only its events.
            if (it->attemptId == currentAttemptId) {
                // The attempt's record is frozen with its outcome, cleanup and
                // EOS identity; /state keeps answering after the session is gone.
                publishEvidence(terminal, terminalRoute, terminalStats, nowNs, it->evidence);
                lastSessionPhase.reset();
                attemptStartedNs = -1;
                sessionUri.clear();
                attemptDisplayTitle.clear();
                attemptDirectPlay.reset();
                {
                    std::lock_guard<std::mutex> lock(grantRenewalMutex);
                    if (activeGrantAttemptId == it->attemptId) {
                        activeGrantControl.reset();
                        activeGrantAttemptId = 0;
                        grantRenewalAsks.clear();
                    }
                }
                attemptIdentity.clear();
                attemptIdentityStrength = media::IdentityStrength::Unknown;
                attemptEtherWatchedId.clear();
                resumeCallbackBase.reset();
                resumePending = false;
                if (application) {
                    if (!stopped)
                        application->setSourceStatus("Stop failed: " + stopError);
                    else
                        application->setSourceStatus(it->status);
                }
            }
            it = ending.erase(it);
        }
    };

    // The device binding of the platform-neutral application: the media attempt
    // (demux, pipeline, evidence, persistence) stays here; the application owns
    // admission, the exported-window wait, cancellation and player input.
    // Per-frame frame-budget sample (fixed struct; reset at frame start).
    platform::FrameSample frameSample;
    bool subtitleOverlayVisible = false;
    int subtitleOverlayArea = 0;
    bool hasLastSubtitle = false;
    player::SubtitleKey lastSubtitleKey;
    uint64_t lastSubtitleSerial = 0;
    platform::PlayerBinding playbackBinding;
    if (shellRuntime) {
        auto beginOpen = [&](const std::string& uri, const std::string& windowId,
                             const media::DirectPlayBinding* directPlay,
                             std::string& error) -> platform::PlayerBinding::OpenState {
            platform::crash::breadcrumb("main:beginOpen");
            media::SessionConfig sessionConfig;
            // Production TV feed pacing: 3 s horizon + 6 ms/48-attempt budget
            // keeps Starfish topped up across 4K DV FEL + DTS/TrueHD peaks.
            sessionConfig.feed.maxFeedAheadNs = 3000LL * 1000 * 1000;
            sessionConfig.feed.maxAttemptsPerWake = 48;
            sessionConfig.feed.maxWorkNs = 6LL * 1000 * 1000;
            // The attempt identity is allocated here, once per open.
            sessionConfig.attemptId = nextPlaybackAttempt++;
            if (directPlay != nullptr) {
                const media::DirectPlayBinding bindingForRenewal = *directPlay;
                sessionConfig.onDirectPlayRenewalRequested =
                    [&, bindingForRenewal](uint64_t renewalAttempt, uint64_t oldGeneration) {
                        std::lock_guard<std::mutex> lock(grantRenewalMutex);
                        grantRenewalAsks.push_back(
                            GrantRenewalAsk{renewalAttempt, oldGeneration, bindingForRenewal});
                    };
            }
            // The probe publishes its inventory and waits: the start position
            // is the viewer's answer (Resume/Start over), never an assumption,
            // so a remembered position is not applied here.
            sessionConfig.awaitStartDecision = true;
            // libass runs with ASS_FONTPROVIDER_NONE (webOS has no fontconfig),
            // and SubtitleCompositor's built-in style names "DejaVu Sans".
            // Always pass the packaged DejaVuSans.ttf (not the UI's Inter face)
            // so font lookup succeeds instead of reporting "no_font" and
            // composing empty frames.
            sessionConfig.subtitleFontPath = appDir + "/DejaVuSans.ttf";
            // The subtitle canvas is the display surface, not the video: a cue
            // laid out for a 320x180 stream would land tiny in the corner of
            // the panel.
            sessionConfig.displayWidth = surface.width();
            sessionConfig.displayHeight = surface.height();
            sessionConfig.transportMode = configuredMode;
            platform::crash::breadcrumb("main:makeStarfishPipeline");
            session = std::make_unique<media::PlayerSession>(
                mediaIo, player::makeStarfishPipeline(), sessionConfig);
            // Bound once per attempt: the session hands over each newly composed
            // subtitle frame (one per render serial), and Surface draws it above
            // the video plane and below the HUD. An invisible frame clears the
            // overlay, so a seek or "off" never leaves the old cue on screen.
            session->setSubtitleOverlaySink([&surface, &frameSample, &subtitleOverlayVisible,
                                            &subtitleOverlayArea, &hasLastSubtitle,
                                            &lastSubtitleKey, &lastSubtitleSerial,
                                            &callbacksFenced](
                                               const player::SubtitleFrame& frame) {
                if (callbacksFenced.load()) return;
                const auto uploadStart = std::chrono::steady_clock::now();
                surface.setSubtitleFrame(frame);
                const auto uploadNs =
                    std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now() - uploadStart)
                        .count();
                platform::frameSampleAddPhase(frameSample,
                                              platform::FramePhaseMetric::SubtitleUpload,
                                              uploadNs > 0 ? static_cast<std::uint64_t>(uploadNs)
                                                           : 0);
                subtitleOverlayVisible = frame.visible && frame.width > 0 && frame.height > 0;
                subtitleOverlayArea = subtitleOverlayVisible ? frame.width * frame.height : 0;
                // The surface uploads only on a new identity/serial; count the
                // bytes that upload will carry, not a repeat of unchanged pixels.
                if (subtitleOverlayVisible && frame.renderSerial != 0 &&
                    (!hasLastSubtitle || frame.renderSerial != lastSubtitleSerial ||
                     !(frame.key == lastSubtitleKey))) {
                    lastSubtitleSerial = frame.renderSerial;
                    lastSubtitleKey = frame.key;
                    hasLastSubtitle = true;
                    frameSample.uploadOps += 1;
                    frameSample.uploadBytes += frame.rgba.size();
                    frameSample.hasUploads = true;
                }
            });
            media::PlaybackRequest req;
            // A pasted link may spell its scheme in any case; the transport is
            // not obliged to accept that spelling, so it is normalised here,
            // once, before the attempt and its stored identity are created.
            req.source.uri = media::SourceResolver::normalizeScheme(uri);
            if (directPlay != nullptr) {
                // The grant is the only media path: strict expectations travel
                // privately into PlayerSession/MediaIo/RangeAvio. No fallback.
                req.source.uri = directPlay->mediaUrl;
                req.source.type = media::SourceType::Http;
                req.source.available = true;
                req.source.versionId = directPlay->displayLabel();
                req.source.sourceId = directPlay->identityKey();
                req.source.directPlay = *directPlay;
            }
            req.windowId = windowId;
            attemptStartedNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                   std::chrono::steady_clock::now().time_since_epoch())
                                   .count();
            currentAttemptId = sessionConfig.attemptId;
            probeRefusal.clear();
            lastTerminalReason = player::TerminalReason::None;
            lastTerminalError.clear();
            lastVerifiedPositionNs.reset();
            platform::crash::breadcrumb("main:beforeSessionOpen");
            if (session->open(req, error)) {
                platform::crash::breadcrumb("main:afterSessionOpen");
                // For direct play the signed media URL stays out of stored/
                // displayed fields: the safe stable label is used instead.
                sessionUri = directPlay ? directPlay->displayLabel() : req.source.uri;
                attemptDisplayTitle =
                    directPlay
                        ? (directPlay->displayTitle.empty() ? std::string("Ether direct play")
                                                            : directPlay->displayTitle)
                        : media::displayTitle(sessionUri);
                attemptDirectPlay =
                    directPlay ? std::optional<media::DirectPlayBinding>(*directPlay)
                               : std::nullopt;
                if (directPlay != nullptr) {
                    std::lock_guard<std::mutex> lock(grantRenewalMutex);
                    activeGrantControl = session->directPlayControl();
                    activeGrantAttemptId = sessionConfig.attemptId;
                }
                attemptSourceId = req.source.sourceId;
                lastCheckpointPositionNs = 0;
                attemptIdentity.clear(); // captured from this attempt's probe
                attemptIdentityStrength = media::IdentityStrength::Unknown;
                attemptEtherWatchedId.clear();
                resumeCallbackBase.reset();
                resumePending = false;
                // Admission is not playback: the inventory and the phase come
                // from observed evidence. The request names the source CATEGORY
                // only: a signed link never enters the recorder.
                SILO_EVENT(platform::EventCode::SessionOpenRequested,
                           {.attempt = currentAttemptId,
                            .a = static_cast<std::int64_t>(
                                directPlay ? platform::SourceCategory::Ether
                                           : sourceCategoryOf(req.source.type))});
                return platform::PlayerBinding::OpenState::Probing;
            }
            // A refused open is a terminal attempt like any other: its evidence
            // is published and frozen by the single teardown path, never
            // dropped with the object.
            SILO_EVENT(platform::EventCode::SessionOpenFailed,
                       {.level = platform::Level::Warn,
                        .attempt = currentAttemptId,
                        .a = static_cast<std::int64_t>(
                            directPlay ? platform::SourceCategory::Ether
                                       : sourceCategoryOf(req.source.type))});
            beginEndSession(media::SessionOutcome::Failed, "Cannot play: " + error);
            return platform::PlayerBinding::OpenState::Failed;
        };
        playbackBinding.open = [beginOpen](const std::string& uri, const std::string& windowId,
                                           std::string& error) {
            return beginOpen(uri, windowId, nullptr, error);
        };
        playbackBinding.openGrant = [beginOpen](const std::string& uri, const std::string& windowId,
                                                const media::DirectPlayBinding& binding,
                                                std::string& error) {
            return beginOpen(uri, windowId, &binding, error);
        };
        // The probe reports only what the session observed: the inventory is
        // published (awaiting the start decision), still opening, or terminal.
        playbackBinding.poll = [&](std::string& error) {
            if (!session) {
                error = probeRefusal.empty() ? std::string("no probing attempt") : probeRefusal;
                return platform::PlayerBinding::OpenState::Failed;
            }
            const media::SessionSnapshot snap = session->snapshot();
            switch (snap.phase) {
                case media::SessionPhase::AwaitingStartDecision:
                    return platform::PlayerBinding::OpenState::AwaitingStartDecision;
                case media::SessionPhase::Terminal:
                    error = snap.error.empty() ? std::string("the probe ended") : snap.error;
                    return platform::PlayerBinding::OpenState::Failed;
                default:
                    return platform::PlayerBinding::OpenState::Probing;
            }
        };
        // The immutable inventory of the probed resource: identity, duration
        // and the chapter list built once by the session. This is also where
        // the attempt's one identity is captured.
        playbackBinding.probe = [&]() {
            platform::ProbeFacts facts;
            if (!session) return facts;
            media::IdentityStrength strength = media::IdentityStrength::Unknown;
            std::string digest;
            const auto inventory = session->inventory();
            if (inventory) {
                // The choosers' rows are the streams the probe actually read.
                facts.streams = inventory->streams;
                strength = inventory->identityStrength;
                // One digest per strength, never both: a weak observation is
                // kept apart from a verified one for its whole life.
                digest = strength == media::IdentityStrength::Verified
                             ? inventory->resourceIdentity
                         : strength == media::IdentityStrength::Uncertain
                             ? inventory->uncertainIdentity
                             : std::string();
            }
            // The identity of THIS attempt: the digest the probe observed for
            // the opened bytes, or the local file's stat identity. A network
            // resource that observed nothing leaves it empty, which stays
            // unknown instead of becoming a URI-derived guess.
            // Policy for a digest backed only by origin+path+length (no strong
            // validator): durable network resume is OFFERED as a question and
            // never claimed verified, because the viewer answers it before
            // anything plays. Withholding it instead would drop every server
            // that sends no validator, which is the case this fix is for.
             attemptIdentity = media::mediaIdentity(sessionUri, digest);
            attemptIdentityStrength =
                attemptIdentity.empty() ? media::IdentityStrength::Unknown
                : digest.empty()        ? media::IdentityStrength::Verified
                                        : strength;
            if (attemptDirectPlay) {
                // Stable resume identity: scope + item + edition + representation,
                // never the rotating media URL or renewal credential. The pinned
                // validator was already revalidated by the strict reader.
                attemptIdentity = attemptDirectPlay->identityKey();
                const bool verified = inventory && inventory->directPlayBytesVerified;
                attemptIdentityStrength =
                    verified ? media::IdentityStrength::Verified
                             : media::IdentityStrength::Unknown;
            }
            facts.resourceIdentity = attemptIdentity;
            facts.identityStrength = attemptIdentityStrength;
            // The probe's own start decision: the route refused the preferred
            // track but a supported alternate exists, so the viewer chooses.
            if (session) {
                const media::SessionSnapshot snap = session->snapshot();
                facts.audioChoiceRequired = snap.dispositionKnown &&
                                            snap.disposition ==
                                                player::RouteDisposition::AudioChoiceRequired;
            }
            if (const player::ChapterNavigation* chapters = session->chapters())
                facts.chapters = std::make_shared<const player::ChapterNavigation>(*chapters);
            return facts;
        };
        // The viewer's answers become the start request on the same demux
        // attempt: continueOpen never reopens the resource, and the chosen audio
        // stream is the one the route resolves (-1 keeps the planned route).
        playbackBinding.start = [&](std::int64_t startNs, int audioIndex, std::string& error) {
            if (!session) {
                error = "no probed attempt";
                return false;
            }
            if (session->continueOpen(startNs, audioIndex)) return true;
            // The session's own reason names the track it refused; it keeps the
            // resource open so another choice can be made.
            error = session->snapshot().error;
            if (error.empty()) error = "the session refused the start";
            return false;
        };
        playbackBinding.awaitingStart = [&] {
            return session && session->snapshot().phase == media::SessionPhase::AwaitingStartDecision;
        };
        playbackBinding.pause = [&](std::string&) {
            if (!session || !session->pause()) return false;
            persistProgress(/*force=*/true); // a pause is a checkpoint of its own
            return true;
        };
        playbackBinding.resume = [&](std::string&) {
            if (!session) return false;
            // Baseline before the call: a PLAYING callback raised from inside
            // Play() is fresh evidence for this resume, the pre-pause one is not.
            const uint64_t transport = session->pipelineStats().playingCallbacks;
            if (!session->play()) return false;
            resumeCallbackBase = transport;
            resumePending = true;
            return true;
        };
        // Back / an explicit stop: admitted, never awaited. The attempt's own
        // thread tears it down while the frame loop keeps rendering.
        playbackBinding.stop = [&](const std::string& status, std::string&) {
            beginEndSession(media::SessionOutcome::UserStop, status);
            return true;
        };
        playbackBinding.stopping = [&] {
            for (const EndingAttempt& entry : ending)
                if (!entry.session->teardown().completed.load()) return true;
            return false;
        };
        playbackBinding.seekTo = [&](std::int64_t targetNs, std::string&) {
            return session && session->seekToNs(targetNs);
        };
        playbackBinding.seekChapter = [&](int index, std::string&) {
            return session && session->seekChapter(index);
        };
        // Durable facts of this attempt, keyed by its own identity only: an
        // unknown identity has nothing to resume from.
        playbackBinding.resumeFacts = [&](const std::string&) {
            platform::ResumeFacts facts;
            facts.identity = attemptIdentity;
            if (facts.identity.empty()) return facts;
            if (const media::LibraryEntry* entry = libraryFind(facts.identity)) {
                facts.identityStrength = entry->identityStrength;
                facts.watched = entry->watched;
                facts.positionNs = entry->positionNs;
            }
            return facts;
        };
        playbackBinding.active = [&] { return session != nullptr; };
        playbackBinding.playingObserved = [&] {
            return session && session->snapshot().playingObserved;
        };
        playbackBinding.holdReason = [&] {
            return session ? session->snapshot().holdReason : player::HoldReason::None;
        };
        playbackBinding.terminalReason = [&] { return lastTerminalReason; };
        playbackBinding.terminalError = [&] { return lastTerminalError; };
        playbackBinding.verifiedPosition = [&] { return lastVerifiedPositionNs; };
        playbackBinding.hudModel = [&]() -> ui::PlayerHudModel {
            ui::PlayerHudModel model;
            // The viewer's label, never the transport value: the signed query
            // is a capability and stays in the redacted status/evidence text.
            model.title = !attemptDisplayTitle.empty()
                              ? attemptDisplayTitle
                              : (attemptDirectPlay ? std::string("Ether direct play")
                                                   : media::displayTitle(sessionUri));
            if (session) {
                const media::SessionSnapshot snap = session->snapshot();
                model.paused = snap.phase == media::SessionPhase::Paused;
                // Involuntary rebuffer/buffering is passive informational UI.
                model.buffering = snap.holdReason != player::HoldReason::None;
                if (snap.hasPosition) model.positionNs = snap.positionNs;
                if (snap.durationNs > 0) model.durationNs = snap.durationNs;
                // The chapter the viewer is actually inside, named by the
                // container when it names it. The model falls back to the
                // timestamp itself when the label carries no name.
                if (const player::ChapterNavigation* nav = session->chapters();
                    nav != nullptr && !nav->empty() && snap.hasPosition) {
                    const int index = nav->currentIndex(snap.positionNs);
                    if (index >= 0) {
                        // The label already carries "timestamp - name" for a
                        // named chapter; the HUD draws it verbatim.
                        model.chapterName = nav->entries()[index].label;
                    }
                }
                if (auto inv = session->inventory()) {
                    const player::StreamInfo* vs = nullptr;
                    const player::StreamInfo* as = nullptr;
                    const int activeAudioIdx =
                        session->audioSelection().activeIndex >= 0
                            ? session->audioSelection().activeIndex
                            : snap.audioStream;
                    for (const auto& s : inv->streams) {
                        if (!vs && s.kind == player::StreamKind::Video &&
                            (snap.videoStream < 0 || s.index == snap.videoStream))
                            vs = &s;
                        if (!as && s.kind == player::StreamKind::Audio &&
                            activeAudioIdx >= 0 && s.index == activeAudioIdx)
                            as = &s;
                    }
                    std::string badge;
                    auto addPart = [&](std::string_view part) {
                        if (part.empty()) return;
                        if (!badge.empty()) badge += " \xC2\xB7 ";
                        badge.append(part);
                    };
                    if (vs) {
                        std::string videoRes;
                        if (vs->width >= 3800 || vs->height >= 2000) videoRes = "4K";
                        else if (vs->width >= 1900 || vs->height >= 1000) videoRes = "1080p";
                        else if (vs->width >= 1260 || vs->height >= 700) videoRes = "720p";
                        else if (vs->height > 0) videoRes = std::to_string(vs->height) + "p";
                        if (vs->hasDovi) {
                            const bool felActive = session->pipelineStats().dvFelState == "active";
                            videoRes += (videoRes.empty() ? "" : " ") +
                                        std::string(felActive ? "Dolby Vision FEL"
                                                              : "Dolby Vision");
                        }
                        else if (vs->colorTransfer == 16) videoRes += (videoRes.empty() ? "" : " ") + std::string("HDR10");
                        else if (vs->colorTransfer == 18) videoRes += (videoRes.empty() ? "" : " ") + std::string("HLG");
                        addPart(videoRes);
                        if (vs->codecName == "hevc") addPart("HEVC");
                        else if (vs->codecName == "h264") addPart("H.264");
                        else if (vs->codecName == "av1") addPart("AV1");
                        else if (vs->codecName == "vp9") addPart("VP9");
                    }
                    if (as) {
                        std::string audio;
                        if (as->codecName == "eac3") audio = (as->profile == 30) ? "DD+ Atmos" : "DD+";
                        else if (as->codecName == "ac3") audio = "DD";
                        else if (as->codecName == "truehd") {
                            if (player::earcTrueHdAvailable()) {
                                std::string lowerTitle = as->title;
                                for (char& c : lowerTitle)
                                    c = static_cast<char>(
                                        std::tolower(static_cast<unsigned char>(c)));
                                const bool atmos =
                                    (as->profile == 30) ||
                                    (lowerTitle.find("atmos") != std::string::npos);
                                audio = atmos ? "TrueHD Atmos" : "TrueHD";
                            } else {
                                audio = "TrueHD → DD";
                            }
                        }
                        else if (as->codecName == "dts") audio = "DTS";
                        else if (as->codecName == "aac") audio = "AAC";
                        else if (as->codecName == "flac") audio = "FLAC";
                        else if (as->codecName == "opus") audio = "Opus";
                        const int badgeCh =
                            (as->codecName == "truehd" && !player::earcTrueHdAvailable())
                                ? (as->channels >= 6 ? 6 : as->channels)
                                : as->channels;
                        if (badgeCh >= 8) audio += (audio.empty() ? "" : " ") + std::string("7.1");
                        else if (badgeCh >= 6) audio += (audio.empty() ? "" : " ") + std::string("5.1");
                        else if (badgeCh == 2) audio += (audio.empty() ? "" : " ") + std::string("2.0");
                        addPart(audio);
                    }
                    model.streamBadge = std::move(badge);
                }
            }
            return model;
        };
        // Retained by the application: the terminal record stays answerable
        // after the attempt is gone.
        playbackBinding.evidence = [&] { return sessionPlayerJson; };
        // The attempt's two choosers: the session's own selection facts, and the
        // one path a chosen stream takes. A refusal carries the session's reason
        // back, and the track that was playing keeps playing.
        playbackBinding.audioSelection = [&] {
            if (!session) return player::AudioSelectionResult{};
            player::AudioSelectionResult selection = session->audioSelection();
            // Before any switch the routed track is the one playing, so the menu
            // marks it instead of showing nothing as active.
            if (selection.activeIndex < 0) selection.activeIndex = session->snapshot().audioStream;
            return selection;
        };
        playbackBinding.subtitleSelection = [&] {
            return session ? session->subtitleSelection() : player::SelectionResult{};
        };
        playbackBinding.selectAudio = [&](int streamIndex, std::string& error) {
            if (!session) {
                error = "no playback to switch audio in";
                return false;
            }
            const bool admitted = session->selectAudio(streamIndex);
            error = session->audioSelection().reason;
            return admitted;
        };
        playbackBinding.selectSubtitle = [&](int streamIndex, std::string& error) {
            if (!session) {
                error = "no media is open for a subtitle selection";
                return false;
            }
            const bool selected = session->selectSubtitle(streamIndex);
            error = session->subtitleSelection().error;
            return selected;
        };
        playbackBinding.disableSubtitles = [&](std::string& error) {
            // Nothing is open, so nothing is showing: subtitles are already off.
            if (!session) return true;
            const bool off = session->disableSubtitles();
            error = session->subtitleSelection().error;
            return off;
        };
        playbackBinding.subtitleControls = [&] {
            return session ? session->subtitleControls() : player::SubtitleControls{};
        };
        playbackBinding.subtitleStyleSupported = [&] {
            return session && session->subtitleStyleSupported();
        };
        playbackBinding.subtitleStyleReason = [&] {
            if (!session) return std::string("No subtitle track selected");
            return session->subtitleStyleReason();
        };
        playbackBinding.applySubtitleControls = [&](const player::SubtitleControls& controls,
                                                    std::string& error) {
            if (!session) {
                error = "no playback to change subtitle options in";
                return false;
            }
            return session->setSubtitleControls(controls);
        };
    }
    if (shellRuntime) {
        // The durable source store must be bound BEFORE the shell is handed to
        // the application: unbound, every add/remove is session-only even when
        // a verified state directory exists, and the list silently forgets on
        // relaunch. The worker outlives the runtime (declared above).
        shellRuntime->setSourceStore(&stateWorker);
        // Enable Dolby Vision Profile 7 playback by default on TV for live
        // testing unless explicitly disabled with SILO_DV_P7_RAW=0.
        setenv(platform::Application::kDolbyVisionP7RawFlag, "1", 0);
        application = std::make_unique<platform::Application>(std::move(shellRuntime),
                                                              std::move(playbackBinding));
        application->setTextEngine(fontLoaded ? &textEngine : nullptr);
        application->setProfileScope(ether::catalogueScopeFor(etherSettings).key());
        // Remembered track choices are durable only through the worker's own
        // preference sidecar; the application calls this only after observed
        // playback proved the choice applied.
        application->setPreferenceSink([&stateWorker](const media::TrackPreference& preference) {
            stateWorker.savePreference(preference);
        });
        application->setDirectPlayPinSink(
            [&stateWorker](const media::DirectPlayPin& pin) {
                stateWorker.saveDirectPlayPin(pin);
            });
    }
#endif

    // Debug API (Task 6): flag+token gated, loopback unless the LAN flag
    // is also set. Files live in the dev-mode app dir (override with
    // SILO_DEBUG_DIR); no env var substitutes for the files. Device port
    // 9999 (9998 is taken on the TV — Task 5), override SILO_DEBUG_PORT.
    debugapi::Config debugCfg;
    {
        const char* portEnv = std::getenv("SILO_DEBUG_PORT");
        uint16_t port = portEnv && *portEnv ? (uint16_t)std::atoi(portEnv) : 9999;
        debugCfg = debugapi::loadConfig(appDir + "/debugapi.enabled",
                                        appDir + "/debugapi.token",
                                        appDir + "/debugapi.lan", port);
    }
    const bool debugProjectionEnabled = debugCfg.enabled && !debugCfg.token.empty();
    if (application) {
        application->setStateProjectionEnabled(debugProjectionEnabled);
        application->setSnapshotThrottleMs(250);
    }
    debugapi::Server server;
    // Frame-thread snapshot: every field is read on the owning thread and
    // published immutably; HTTP workers never touch live playback state.
    auto buildState = [&surface, &spike, &application, &launch, &stateDir, &storeReason,
                       &stateCandidates]()
        -> debugapi::State {
            if (application) {
                debugapi::State st = application->snapshot().state;
                st.frames = surface.frames();
                st.presentErrors = surface.presentErrors();
                st.stateStore.durable = stateDir.durable;
                st.stateStore.reason = storeReason(stateDir);
                st.stateStore.candidates = stateCandidates;
                if (application->snapshot().playerOwnsSurface) return st;
                // Typed facts only: the frame path never parses/re-dumps the
                // full player JSON. The HTTP reader composes them into /state.
                debugapi::RemoteState& remote = st.remote;
                remote.present = true;
                remote.rawEvents = surface.rawKeyEvents();
                remote.semanticEvents = surface.semanticKeyEvents();
                remote.keyboardEnters = surface.keyboardEnters();
                remote.keyboardLeaves = surface.keyboardLeaves();
                remote.keyboardOtherSurface = surface.keyboardOtherSurface();
                remote.seats = static_cast<int>(surface.seatCount());
                remote.keyboards = static_cast<int>(surface.keyboardCount());
                remote.lastKeySeat = static_cast<int>(surface.lastKeySeat());
                remote.keyMask = surface.keyMaskUsed();
                remote.keyboardPresent = surface.keyboardPresent();
                const std::vector<uint32_t> codes = surface.recentRawCodes();
                remote.recentCodes.reserve(codes.size());
                for (uint32_t code : codes) remote.recentCodes.push_back(static_cast<int>(code));
                if (!launch.refusal.empty()) st.qaRefusal = launch.refusal;
                return st;
            }
            debugapi::State s;
            s.route = spike.active ? "spike" : "hello";
            if (!launch.refusal.empty()) s.player = nlohmann::json{{"qaRefusal", launch.refusal}}.dump();
            s.focusedElement = "hello";
            s.elements = {{"surface", "hello", "hello", 0, 0, surface.width(), surface.height(), true}};
            s.width = surface.width();
            s.height = surface.height();
            s.frames = surface.frames();
            s.presentErrors = surface.presentErrors();
#ifdef SILO_HAVE_FFMPEG
            if (spike.pipe) {
                const player::PipelineStats st = spike.pipe->stats();
                s.player = player::pipelineStatsJson(st);
                try {
                    using nlohmann::json;
                    auto pj = nlohmann::json::parse(s.player);
                    {
                        std::lock_guard<std::mutex> clock(spike.cueMutex);
                        pj["cue"] = {{"visible", spike.cueVisible}, {"x", spike.cueX}, {"y", spike.cueY},
                                     {"w", spike.cueW}, {"h", spike.cueH}, {"ptsNs", spike.lastCuePtsNs}};
                    }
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

                    // ---- player.schemaVersion = 1 (overnight memo §5) ----
                    // Media timestamps are signed ns, durations/wall in ms on
                    // steady_clock. Unavailable facts stay null: a firmware
                    // resolution cap is not a stream dimension and a segment
                    // dispatch is not a Play acceptance.
                    const auto now = std::chrono::steady_clock::now();
                    const auto msSince = [&now](std::chrono::steady_clock::time_point t) {
                        return std::chrono::duration_cast<std::chrono::milliseconds>(now - t).count();
                    };
                    auto timing = [](uint64_t n, int64_t totalNs, int64_t maxNs) -> json {
                        if (n == 0) return nullptr;
                        return json{{"n", n},
                                    {"avg", (double)totalNs / (double)n / 1e6},
                                    {"p95", nullptr},
                                    {"max", (double)maxNs / 1e6}};
                    };
                    // Freeze terminal measurements: idle rendering after done
                    // must not overwrite the run's timing evidence.
                    if (spike.stage < 3)
                        spike.loopTiming.add(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                 now - spike.loopStartedAt).count());
                    spike.loopStartedAt = now;
                    if (st.frameReady != spike.sampledFrameReady) {
                        spike.sampledFrameReady = st.frameReady;
                        spike.lastFrameAt = now;
                    }
                    const player::StreamInfo* v = spike.demux.findStream(player::StreamKind::Video);
                    const player::StreamInfo* a = audioStreamAt(spike.demux, spike.audioIndex);
                    auto acceptedEnd = [&](player::StreamKind kind) -> json {
                        return spike.sched.hasAccepted(kind) ? json(spike.sched.acceptedEndNs(kind))
                                                             : json(nullptr);
                    };
                    auto minLead = [&](player::StreamKind kind) -> json {
                        if (!spike.sched.hasAccepted(kind)) return nullptr;
                        const auto& sampled =
                            kind == player::StreamKind::Video ? spike.videoLead : spike.audioLead;
                        int64_t ns = spike.sched.minLeadNs(kind);
                        if (sampled.has && sampled.minNs < ns) ns = sampled.minNs;
                        return json(ns / 1e6); // the schema field is milliseconds
                    };
                    auto leadMs = [&](player::StreamKind kind) -> json {
                        if (!spike.sched.hasAccepted(kind) || !st.hasPresentationPts) return nullptr;
                        return (spike.sched.acceptedEndNs(kind) - st.presentationPtsNs) / 1e6;
                    };
                    const json presentation = st.hasPresentationPts ? json(st.presentationPtsNs) : json(nullptr);
                    // Equivalent-artifact comparison: observed is hashed on the
                    // device, staged came from the runner. null when either side
                    // is unavailable (never a guessed match).
                    const player::RunIdentity runIdentity{
                        spike.runId, spike.observedBinarySha256, spike.stagedBinarySha256,
                        spike.observedFixtureSha256, spike.stagedFixtureSha256};

                    pj["schemaVersion"] = 1;
                    {
                        auto run = nlohmann::json::parse(player::runIdentityJson(runIdentity));
                        run["gitSha"] = SILO_VERSION;
                        run["mode"] = spike.mode;
                        run["firmware"] = nullptr;
                        run["elapsedMs"] = msSince(spike.startedAt);
                        run["snapshotSeq"] = ++spike.snapshotSeq;
                        pj["run"] = std::move(run);
                    }
                    const char* stageName = spike.stage == 1 ? "feeding"
                                           : spike.stage == 2 ? "draining"
                                           : spike.stage == 3 ? "done"
                                           : spike.stage == 4 ? "failed" : "waiting";
                    pj["session"] = {
                        {"generation", st.generation},
                        {"segmentId", nullptr},
                        {"stage", stageName},
                        {"outcome", spike.stage == 3 ? json("done")
                                   : spike.stage == 4 ? json("failed") : json(nullptr)},
                        {"loaded", st.loaded},
                        {"playAccepted", st.playAccepted},
                        {"playingObserved", st.playingObserved},
                        {"demuxEof", spike.demux.eof()},
                        {"eosRequested", st.eosRequested},
                        {"eosCompleted", st.eosCompleted},
                        // Evidence keyed by generation AND request id: a
                        // completion is only meaningful for the request that
                        // reserved it in that generation.
                        {"eosPending", st.eosPending},
                        {"eosPendingGeneration", st.eosPendingGeneration},
                        {"eosSettledRequest", st.eosSettledRequest},
                        {"eosSettledGeneration", st.eosSettledGeneration},
                        {"eosStaleRejected", st.eosStaleRejected},
                        {"eosHardFenced", st.eosHardFenced},
                        {"unloadCompleted", st.unloadCompleted},
                    };
                    pj["clock"] = {
                        {"presentationPtsNs", presentation},
                        {"presentationAgeMs", st.frameReady > 0 ? json(msSince(spike.lastFrameAt)) : json(nullptr)},
                        {"frameReadyCount", st.frameReady},
                        {"fencedFrames", st.fencedFrames},
                        {"playbackRate", nullptr}, // not measured
                        {"maxCallbackGapMs", st.frameReady > 1 ? json(st.maxCallbackGapMs) : json(nullptr)},
                        {"droppedFrames", st.droppedFrames},
                    };
                    pj["video"] = {
                        {"streamIndex", spike.videoIndex >= 0 ? json(spike.videoIndex) : json(nullptr)},
                        {"sourceCodec", v ? json(v->codecName) : json(nullptr)},
                        {"wireCodec", v ? json(player::pipelineCodecName(v->codecName)) : json(nullptr)},
                        {"profile", v ? json(v->profile) : json(nullptr)},
                        {"fedPackets", st.fedVideoPackets},
                        {"fedBytes", st.fedVideoBytes},
                        {"lastFedPtsNs", st.hasLastFedVideoPts ? json(st.lastFedVideoPtsNs) : json(nullptr)},
                        {"maxFedEndNs", acceptedEnd(player::StreamKind::Video)},
                        {"leadMs", leadMs(player::StreamKind::Video)},
                        {"minLeadMs", minLead(player::StreamKind::Video)},
                        {"queuePackets", spike.videoQ.size()},
                        {"queueBytes", spike.videoQ.bytes()},
                        {"feedFullCount", spike.sched.refusals(player::StreamKind::Video)},
                        {"maxFeedGapMs", nullptr}, // not measured
                        {"width", v && v->width > 0 ? json(v->width) : json(nullptr)},
                        {"height", v && v->height > 0 ? json(v->height) : json(nullptr)},
                        {"fpsRate", v && v->fpsRate > 0 ? json(v->fpsRate) : json(nullptr)},
                        {"fpsScale", v && v->fpsScale > 0 ? json(v->fpsScale) : json(nullptr)},
                        {"hdrType", pj["hdrType"]},
                        {"dvProfile", v && v->hasDovi ? json(v->dovi.profile) : json(nullptr)},
                        {"dvCompatibilityId", v && v->hasDovi ? json(v->dovi.blSignalCompatibilityId) : json(nullptr)},
                        {"elPresent", v && v->hasDovi ? json(v->dovi.elPresent) : json(nullptr)},
                        {"rpuPresent", v && v->hasDovi ? json(v->dovi.rpuPresent) : json(nullptr)},
                        {"exportedReady", surface.exportedReady()},
                    };
                    pj["audio"] = {
                        {"streamIndex", spike.audioIndex >= 0 ? json(spike.audioIndex) : json(nullptr)},
                        {"sourceCodec", spike.audioRoute.sourceCodec.empty() ? json(nullptr)
                                                                             : json(spike.audioRoute.sourceCodec)},
                        {"wireCodec", spike.audioRoute.wireCodec.empty() ? json(nullptr)
                                                                         : json(spike.audioRoute.wireCodec)},
                        {"profile", a ? json(a->profile) : json(nullptr)},
                        {"fedPackets", st.fedAudioPackets},
                        {"fedBytes", st.fedAudioBytes},
                        {"lastFedPtsNs", st.hasLastFedAudioPts ? json(st.lastFedAudioPtsNs) : json(nullptr)},
                        {"maxFedEndNs", acceptedEnd(player::StreamKind::Audio)},
                        {"leadMs", leadMs(player::StreamKind::Audio)},
                        {"minLeadMs", minLead(player::StreamKind::Audio)},
                        {"queuePackets", spike.audioQ.size()},
                        {"queueBytes", spike.audioQ.bytes()},
                        {"feedFullCount", spike.sched.refusals(player::StreamKind::Audio)},
                        {"maxFeedGapMs", nullptr}, // not measured
                        {"sampleRateHz", a ? json(a->sampleRate) : json(nullptr)},
                        {"channels", a ? json(a->channels) : json(nullptr)},
                        {"layout", nullptr}, // not exposed by the demuxer
                        {"framing", a && a->codecName == "aac"
                                        ? json(a->extradata.empty() ? "adts" : "raw") : json(nullptr)},
                        {"route", !spike.audioRoute.attached() ? json("none")
                                  : spike.audioRoute.softwareOutput ? json("software")
                                                                    : json("passthrough")},
                        {"trackSelected", spike.activeAudio.load() >= 0
                                              ? json(spike.activeAudio.load()) : json(nullptr)},
                        {"bufferUsedBytes", nullptr},   // not observable
                        {"bufferTotalBytes", nullptr},  // not observable
                        {"presentedPtsNs", nullptr},    // independent audio clock unobservable
                    };
                    // Structured records for the typed group; the flat
                    // recentEvents strings above stay for compatibility.
                    json events = pj.contains("recentEventRecords")
                                      ? pj["recentEventRecords"] : json::array();
                    pj["pipeline"] = {
                        {"bufferLowCount", nullptr}, // firmware does not identify the stream
                        {"bufferFullCount", st.bufferFullEvents},
                        {"feedErrors", st.feedErrors},
                        {"errors", st.errors},
                        {"firstError", st.firstError.empty() ? json(nullptr) : json(st.firstError)},
                        {"lastError", st.lastError.empty() ? json(nullptr) : json(st.lastError)},
                        {"recentEvents", std::move(events)},
                    };
                    // Terminal measurements are final: idle rendering after
                    // done keeps adding samples and would overwrite them.
                    if (spike.stage >= 3 && !spike.timingFrozen) {
                        spike.frozenRender = surface.renderTiming();
                        spike.frozenSwap = surface.swapTiming();
                        spike.timingFrozen = true;
                    }
                    const auto rt = spike.timingFrozen ? spike.frozenRender : surface.renderTiming();
                    const auto sw = spike.timingFrozen ? spike.frozenSwap : surface.swapTiming();
                    // Flat compatibility fields (same measurements).
                    pj["renderMs"] = {{"avg", rt.avgMs}, {"max", rt.maxMs}, {"p95", rt.p95Ms}, {"n", rt.samples}};
                    pj["swapMs"] = {{"avg", sw.avgMs}, {"max", sw.maxMs}, {"p95", sw.p95Ms}, {"n", sw.samples}};
                    pj["timing"] = {
                        {"loopMs", timing(spike.loopTiming.n, spike.loopTiming.totalNs, spike.loopTiming.maxNs)},
                        {"renderMs", {{"n", rt.samples}, {"avg", rt.avgMs}, {"p95", rt.p95Ms}, {"max", rt.maxMs}}},
                        {"swapMs", {{"n", sw.samples}, {"avg", sw.avgMs}, {"p95", sw.p95Ms}, {"max", sw.maxMs}}},
                        {"demuxMs", timing(spike.demuxTiming.n, spike.demuxTiming.totalNs, spike.demuxTiming.maxNs)},
                        {"feedMs", timing(spike.feedTiming.n, spike.feedTiming.totalNs, spike.feedTiming.maxNs)},
                    };
                    // Invalid callback text must never escape: replace, not throw.
                    s.player = pj.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
                } catch (...) {
                }
            }
            if (spike.active && spike.stage == 4) {
                // Surface spike failure in player JSON for /state asserts.
                if (s.player == "{}") {
                    nlohmann::json err;
                    err["error"] = player::sanitizeUtf8(spike.error, 512);
                    s.player = err.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
                }
            }
            if (surface.exportedReady()) {
                // Fold export state into the player object log-wise via route tag.
                s.route += ":exported";
            }
#endif
            return s;
    };
    {
        server.setScreenshotProvider([&surface](std::string& png) { return surface.captureFramePNG(png); });
        // One admission path for both input sources: a physical key and a
        // debug key are the same AppCommand in the same bounded FIFO, so
        // /commands answers for both (X2 unification). In spike mode there is
        // no command queue, so /input has no admission and refuses.
        if (application) {
            server.setKeySubmitHandler([app = application.get()](ui::RemoteKey key) {
                debugapi::Server::CommandAck ack;
                const platform::CommandAck admitted = app->submit(
                    platform::AppCommand{platform::AppCommand::Kind::Key, key, {}});
                ack.accepted = admitted.accepted;
                ack.id = admitted.id;
                ack.error = admitted.error;
                return ack;
            });
            server.setSourceHandler([app = application.get()](const std::string& uri, bool add) {
                debugapi::Server::CommandAck ack;
                const platform::CommandAck admitted = app->submit(
                    platform::AppCommand{add ? platform::AppCommand::Kind::AddSource
                                             : platform::AppCommand::Kind::RemoveSource,
                                         ui::RemoteKey::Enter, uri});
                ack.accepted = admitted.accepted;
                ack.id = admitted.id;
                ack.error = admitted.error;
                return ack;
            });
            server.setOpenHandler([app = application.get()](const std::string& uri) {
                debugapi::Server::CommandAck ack;
                const platform::CommandAck admitted = app->submit(
                    platform::AppCommand{platform::AppCommand::Kind::OpenSource,
                                         ui::RemoteKey::Enter, uri});
                ack.accepted = admitted.accepted;
                ack.id = admitted.id;
                ack.error = admitted.error;
                return ack;
            });
            server.setCommandLookup([app = application.get()](std::uint64_t id) -> std::string {
                const platform::CommandResult result = app->completion(id);
                const char* name = "idle";
                switch (result.state) {
                    case platform::CommandResult::State::Applied: name = "applied"; break;
                    case platform::CommandResult::State::Rejected: name = "rejected"; break;
                    case platform::CommandResult::State::Cancelled: name = "cancelled"; break;
                    case platform::CommandResult::State::Expired: name = "expired"; break;
                    case platform::CommandResult::State::SessionOnly: name = "session-only"; break;
                    default: break;
                }
                return nlohmann::json{{"id", id},
                                      {"state", name},
                                      {"error", result.error},
                                      {"routeGeneration", result.routeGeneration}}
                    .dump();
            });
        }
        surface.setImeHandlers(
            [liveShell, &callbacksFenced](std::string text) {
                if (callbacksFenced.load() || !liveShell) return;
                std::string err;
                (void)liveShell->commitSearchText(text, err);
            },
            [liveShell, &callbacksFenced]() {
                if (callbacksFenced.load() || !liveShell) return;
                (void)liveShell->eraseSearchBackward();
            },
            [liveShell, &callbacksFenced]() {
                if (callbacksFenced.load() || !liveShell) return;
                liveShell->submitSearchFromIme();
            },
            [liveShell, &callbacksFenced]() {
                if (callbacksFenced.load() || !liveShell) return;
                liveShell->onImePanelHidden();
            });
        if (liveShell) {
            liveShell->setNativeImeAvailable(surface.imeAvailable());
            liveShell->setVoiceInputHandler([&surface, liveShell]() {
                if (!surface.showImePanel(liveShell->activeImeText())) {
                    liveShell->setSearchStatus("Voice / TV keyboard unavailable on this firmware");
                }
            });
        }
        surface.setRemoteKeyHandler([app = application.get(), &callbacksFenced](ui::RemoteKey key) {
            if (callbacksFenced.load()) return; // fence late callbacks during close
            // Physical arrival is recorded separately from admission: "the TV
            // never delivered the key" and "the FIFO refused it" are different
            // answers, and the command id links the two.
            if (app) {
                const platform::CommandAck ack = app->submit(
                    platform::AppCommand{platform::AppCommand::Kind::Key, key, {}});
                SILO_EVENT(platform::EventCode::InputReceived,
                           {.commandId = ack.id,
                            .a = static_cast<std::int64_t>(key),
                            .b = ack.accepted ? 1 : 0});
                if (ack.accepted) return;
            }
            std::cerr << "silo: input key " << static_cast<int>(key) << std::endl;
        });
        // Publish the first real snapshot BEFORE the server accepts
        // requests when diagnostics are actually enabled; a disabled server
        // pays no projection/copy/serialization on the frame path.
        if (debugProjectionEnabled) server.publishState(buildState());
        server.start(debugCfg); // a refusal is the server's own debugapi.disabled event
    }
    // ---- H5: one idempotent PlatformClose owns the entire shutdown path ----
    bool frameLoopBreakRequested = false;
    bool shutdownPathRan = false;
    bool mediaIoStopRequested = false;
    bool mediaIoJoined = false;
    bool stateWorkerJoined = false;
    platform::CloseHooks closeHooks;
    closeHooks.stopAcceptingInputAndJobs = [&] {
        SILO_EVENT(platform::EventCode::AppCloseRequested,
                   {.a = static_cast<std::int64_t>(platformClose.reason())});
        surface.setRemoteKeyHandler(nullptr);
        surface.setImeHandlers(nullptr, nullptr, nullptr);
        surface.syncImeState(false, false);
        if (application) application->stopAcceptingInput();
        platform::recorder().setActive(false);
    };
    closeHooks.fenceLateCallbacks = [&] {
        callbacksFenced.store(true);
        surface.setRemoteKeyHandler(nullptr);
        surface.setImeHandlers(nullptr, nullptr, nullptr);
    };
    closeHooks.requestMediaStop = [&] {
        closingDrain = true;
        // Cancel in-flight network work (Ether catalogue) immediately.
        if (application) application->requestNetworkStop();
        // Make sure the current attempt's async teardown is running. Its own
        // thread owns the bounded media close + pipeline unload, so no platform
        // callback ever waits on it.
        if (session) {
            const media::SessionSnapshot snap = session->snapshot();
            media::SessionOutcome reason = media::SessionOutcome::UserStop;
            if (snap.phase == media::SessionPhase::Terminal) {
                if (snap.outcome == media::SessionOutcome::NaturalEnd ||
                    snap.outcome == media::SessionOutcome::Cancelled ||
                    snap.outcome == media::SessionOutcome::Failed)
                    reason = snap.outcome;
            }
            beginEndSession(reason, "Stopped");
        }
    };
    closeHooks.persistVerifiedCheckpoint = [&] {
        // Persist only the last verified checkpoint of every attempt whose
        // teardown is being drained (current attempt was just moved to ending).
        std::vector<const EndingAttempt*> entries;
        entries.reserve(ending.size() + (session ? 1 : 0));
        std::vector<platform::CloseCheckpointCandidate> candidates;
        candidates.reserve(ending.size() + (session ? 1 : 0));
        auto addCandidate = [&](const EndingAttempt& entry) {
            if (!entry.session) return;
            const media::SessionSnapshot snap = entry.session->snapshot();
            platform::CloseCheckpointCandidate candidate;
            candidate.identity =
                entry.identityStrength == media::IdentityStrength::Unknown ? std::string()
                                                                           : entry.identity;
            candidate.hasPosition = snap.hasPosition;
            candidate.positionVerified = snap.positionVerified;
            candidate.positionNs = snap.positionNs;
            candidate.durationNs = snap.durationNs;
            candidate.sourceIndex = entries.size();
            entries.push_back(&entry);
            candidates.push_back(std::move(candidate));
        };
        for (const EndingAttempt& entry : ending) addCandidate(entry);
        if (session) {
            // Snapshot the current attempt's identity fields without moving it.
            platform::CloseCheckpointCandidate candidate;
            const media::SessionSnapshot snap = session->snapshot();
            candidate.identity = attemptIdentityStrength == media::IdentityStrength::Unknown
                                     ? std::string()
                                     : attemptIdentity;
            candidate.hasPosition = snap.hasPosition;
            candidate.positionVerified = snap.positionVerified;
            candidate.positionNs = snap.positionNs;
            candidate.durationNs = snap.durationNs;
            candidate.sourceIndex = entries.size();
            entries.push_back(nullptr);
            candidates.push_back(std::move(candidate));
        }
        for (const platform::CloseCheckpoint& selected :
             platform::selectLastVerifiedCheckpoints(candidates)) {
            const EndingAttempt* entry = entries[selected.sourceIndex];
            if (entry) {
                persistCloseCheckpoint(entry->identity, entry->identityStrength,
                                       entry->session->snapshot(), entry->uri, entry->sourceId,
                                       entry->displayTitle);
            } else if (session) {
                persistCloseCheckpoint(attemptIdentity, attemptIdentityStrength,
                                       session->snapshot(), sessionUri, attemptSourceId,
                                       attemptDisplayTitle);
            }
        }
    };
    closeHooks.requestDiagnosticsStop = [&] {
        // Non-blocking: closes the listener and resolves/cancels a pending
        // screenshot capture; no handler drain or thread join on the frame owner.
        server.requestStop();
    };
    closeHooks.diagnosticsSettled = [&] {
        // Bounded poll (non-blocking drain); PlatformClose owns the deadline.
        return server.pollStop();
    };
    closeHooks.requestOwningThreadsStop = [&] {
        // StateWorker drains its queued verified checkpoint and exits; its
        // bounded join is observed in owningThreadsSettled below.
        stateWorker.requestShutdown();
    };
    closeHooks.owningThreadsSettled = [&]() -> bool {
        const int64_t monoNs =
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch())
                .count();
        // Adopt/join every completed player teardown thread (closingDrain skips
        // duplicate per-attempt persistence: close already wrote the verified
        // checkpoint before this bounded wait).
        pollEndSession(monoNs);
        if (!ending.empty() || session) return false;
        // Sessions have closed their media attempts; now stop the media worker
        // itself and wait for it to release its demuxer-owned resources.
        if (!mediaIoStopRequested) {
            mediaIo.requestStop();
            mediaIoStopRequested = true;
        }
        if (!mediaIo.stopped()) return false;
        if (!mediaIoJoined) {
            if (!mediaIo.joinIfStopped()) return false;
            mediaIoJoined = true;
        }
        // Fence/join the Ether catalogue worker (its network request was
        // cancelled at requestMediaStop) and the state worker drain.
        if (application) {
            if (!application->shutdownSettled()) return false;
            if (!application->joinShutdownIfStopped()) return false;
        }
        if (!stateWorker.stopped()) return false;
        if (!stateWorkerJoined) {
            if (!stateWorker.joinIfStopped()) return false;
            stateWorkerJoined = true;
        }
        return true;
    };
    closeHooks.stopRendering = [&] {
        surface.stopRendering();
    };
    closeHooks.releaseMediaBinding = [&] {
        // Release the frame-owned spike pipeline (QA mode) and the exported
        // media/export binding before the surface it depends on is destroyed.
        if (spike.pipe) {
            std::string unloadError;
            (void)spike.pipe->unload(1500, unloadError);
            spike.pipe.reset();
        }
        surface.releaseMediaBinding();
    };
    closeHooks.releaseGlResources = [&] { surface.releaseGlResources(); };
    closeHooks.destroyEglResources = [&] { surface.destroyEglResources(); };
    closeHooks.destroyWaylandObjects = [&] { surface.destroyWaylandObjects(); };
    closeHooks.flushDisplay = [&] { surface.flushDisplay(); };
    closeHooks.disconnectDisplay = [&] { surface.disconnectDisplay(); };
    closeHooks.releaseHandleState = [&] {
        // All owning threads are joined; the surface is deterministically
        // closed. Release application/UI handle state before the loop breaks.
        if (session) session.reset();
        ending.clear();
        liveShell = nullptr;
        if (application) application.reset();
        shellRuntime.reset();
        library.reset();
        appliedLibrary.reset();
        sessionPlayerJson.clear();
    };
    closeHooks.breakFrameLoop = [&] { frameLoopBreakRequested = true; };
    closeHooks.recordOutcome = [](const platform::CloseOutcome& outcome) {
        if (outcome.cleanupComplete) {
            SILO_EVENT(platform::EventCode::AppCloseCompleted,
                       {.a = 1,
                        .b = static_cast<std::int64_t>(outcome.elapsedNs / 1000000LL)});
        } else {
            SILO_EVENT(platform::EventCode::AppCloseIncomplete,
                       {.level = platform::Level::Warn,
                        .a = static_cast<std::int64_t>(outcome.incompleteStage),
                        .b = static_cast<std::int64_t>(outcome.reason)});
            std::cerr << "silo: close incomplete at stage "
                      << platform::closeStageName(outcome.incompleteStage)
                      << " reason=" << platform::closeReasonName(outcome.reason) << std::endl;
        }
    };
    platformClose.setHooks(std::move(closeHooks));
    auto runPlatformShutdown = [&] {
        if (shutdownPathRan) return;
        shutdownPathRan = true;
        platformClose.advance();
        // The coordinator itself bounds owningThreadsSettled via its clock;
        // this loop only ticks it and never blocks from a platform callback.
        while (platformClose.state() == platform::CloseState::Closing) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            platformClose.advance();
        }
    };
    if (platformClose.closeRequested()) {
        runPlatformShutdown();
        if (platformClose.terminalExitRequired()) {
            platform::recorder().flush();
            ::_exit(platformClose.terminalExitCode());
        }
        return 0;
    }
    SILO_EVENT(platform::EventCode::AppFrameLoopStarted);
    // Late-progress detection is armed only while the frame loop is running: a
    // suspended app is not a stalled one.
    platform::recorder().setActive(true);
    // The frame phase marker the reporter reads: one atomic store per step, so a
    // stalled frame says WHERE it stopped instead of only that it did.
    std::uint64_t frameIndex = 0;
    const auto elapsedNs = [](std::chrono::steady_clock::time_point start) -> std::uint64_t {
        const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now() - start)
                            .count();
        return ns > 0 ? static_cast<std::uint64_t>(ns) : 0;
    };
    std::chrono::steady_clock::time_point previousFrameStart{};
    bool hasPreviousFrameStart = false;
    constexpr std::uint64_t kFrameBudgetPublishFrames = 60;
    // Compact /state publication key: semantic changes publish promptly; live
    // playback/evidence numbers ride a bounded cadence (10 Hz) instead of
    // copying, parsing and dumping the full player JSON every frame.
    struct DebugPublishKey {
        std::string route, focus, state, rails, hudMenu, font, sourceOutcome, storeReason;
        bool hudVisible = false;
        bool hasChapter = false;
        int chapterCount = 0, chapterCurrent = -1, chapterRequested = -1;
        bool resumeKnown = false;
        std::string resumeStrength, resumeDecision;
        std::optional<int64_t> resumeOffer;
        bool watched = false;
        bool sourceDurable = false, storeDurable = false;
        int sourceCount = 0, sourceSelected = -1;
        size_t elements = 0;
        bool operator==(const DebugPublishKey& o) const = default;
    };
    DebugPublishKey lastDebugKey;
    bool haveDebugKey = false;
    int64_t lastDebugPublishNs = -1;
    int64_t lastEvidenceSerializeNs = -1;
    media::SessionPhase lastEvidencePhase = media::SessionPhase::Idle;
    auto captureDebugKey = [&]() {
        DebugPublishKey k;
        if (application) {
            const debugapi::State& st = application->snapshot().state;
            k.route = st.route;
            k.focus = st.focusedElement;
            k.state = st.state;
            for (const std::string& rail : st.rails) {
                k.rails += rail;
                k.rails.push_back('\0');
            }
            k.elements = st.elements.size();
            k.hudVisible = st.ui.hudVisible;
            k.hudMenu = st.ui.hudMenu;
            k.hasChapter = st.ui.chapter.has_value();
            if (st.ui.chapter) {
                k.chapterCount = st.ui.chapter->count;
                k.chapterCurrent = st.ui.chapter->currentIndex.value_or(-1);
                k.chapterRequested = st.ui.chapter->requestedIndex.value_or(-1);
            }
            k.resumeKnown = st.resume.identityKnown;
            k.resumeStrength = st.resume.identityStrength;
            k.resumeOffer = st.resume.offeredPositionNs;
            k.resumeDecision = st.resume.decision.value_or(std::string());
            k.watched = st.resume.watched;
            k.font = st.font.backend + "|" + st.font.fallbackReason.value_or(std::string());
            k.sourceOutcome = st.sources.outcome;
            k.sourceDurable = st.sources.durable;
            k.sourceCount = st.sources.count;
            k.sourceSelected = st.sources.selectedIndex;
            k.storeDurable = st.stateStore.durable;
            k.storeReason = st.stateStore.reason;
        } else {
            k.route = spike.active ? "spike" : "hello";
            k.state = spike.active ? "spike" : "hello";
            k.focus = "hello";
            k.elements = 1;
        }
        return k;
    };
    for (;;) {
        // Frame order (M2 Task 5): pump input, render once, service a
        // waiting capture for THIS frame, then present, then spike work
        // and state publication below.
        const auto frameStart = std::chrono::steady_clock::now();
        ++frameIndex;
        frameSample = platform::FrameSample{};
        frameSample.frame = frameIndex;
        if (hasPreviousFrameStart) {
            const auto intervalNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                        frameStart - previousFrameStart)
                                        .count();
            if (intervalNs > 0)
                platform::frameSampleAddPhase(frameSample,
                                              platform::FramePhaseMetric::FrameInterval,
                                              static_cast<std::uint64_t>(intervalNs));
        }
        previousFrameStart = frameStart;
        hasPreviousFrameStart = true;
        platform::recorder().frameHeartbeat(platform::FramePhase::Input, frameIndex);
        const auto dispatchStart = std::chrono::steady_clock::now();
        // Wait for the Wayland compositor's wl_surface_frame vsync callback
        // (bounded to 20 ms) while draining remote input events. That starts
        // every frame right at vsync: rock-steady 16.67 ms animation steps,
        // 1-frame input-to-photon latency, and zero 16 ms stall inside glClear().
        if (spike.active) {
            surface.dispatchEvents(spike.nextWaitMs);
        } else {
            surface.waitForVSync(34);
        }
        platform::frameSampleAddPhase(frameSample, platform::FramePhaseMetric::DispatchWait,
                                      elapsedNs(dispatchStart));
        if (surface.displayLost())
            platformClose.requestClose(platform::CloseReason::FatalDisplayLoss);
        if (platformClose.state() == platform::CloseState::Closing) {
            runPlatformShutdown();
            break; // PlatformClose called breakFrameLoop last, after orderly cleanup
        }
        if (application) {
            const ui::FrameTime now = std::chrono::steady_clock::now();
            const int64_t monoNs =
                std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count();
            // Adopt every attempt whose teardown completed on its own thread:
            // this frame never waited for it, it only observed that it finished.
            const auto adoptionStart = std::chrono::steady_clock::now();
            pollEndSession(monoNs);
            platform::frameSampleAddPhase(frameSample, platform::FramePhaseMetric::StateAdoption,
                                          elapsedNs(adoptionStart));
            // The live attempt advances first: its observed facts are this
            // frame's evidence, and a terminal outcome retires the attempt.
            if (session) {
                platform::recorder().frameHeartbeat(platform::FramePhase::SessionTick, frameIndex);
                const auto sessionTickStart = std::chrono::steady_clock::now();
                session->tick(monoNs);
                // Periodic checkpoint: 15 s of verified advancing playback.
                persistProgress(/*force=*/false);
                // The observed outcome decides the terminal path: a cancelled
                // attempt is never reported as a natural end.
                const media::SessionSnapshot snap = session->snapshot();
                if (snap.hasPosition && snap.positionVerified)
                    lastVerifiedPositionNs = snap.positionNs;
                if (snap.terminalReason != player::TerminalReason::None) {
                    lastTerminalReason = snap.terminalReason;
                    lastTerminalError = snap.error;
                }
                // The session's own phase, at the transition: requested is not
                // admitted, admitted is not observed.
                if (!lastSessionPhase || *lastSessionPhase != snap.phase) {
                    SILO_EVENT(platform::EventCode::SessionPhaseChanged,
                               {.attempt = currentAttemptId,
                                .a = lastSessionPhase ? static_cast<std::int64_t>(*lastSessionPhase)
                                                      : -1,
                                .b = static_cast<std::int64_t>(snap.phase)});
                    lastSessionPhase = snap.phase;
                }
                if (snap.phase == media::SessionPhase::Terminal) {
                    switch (snap.outcome) {
                        case media::SessionOutcome::NaturalEnd:
                            beginEndSession(media::SessionOutcome::NaturalEnd, "Finished");
                            break;
                        case media::SessionOutcome::Cancelled:
                            beginEndSession(media::SessionOutcome::Cancelled, "Cancelled");
                            break;
                        case media::SessionOutcome::UserStop:
                            beginEndSession(media::SessionOutcome::UserStop, "Stopped");
                            break;
                        default: {
                            // The attempt never showed a frame: name why, and
                            // name the audio when every track it carries is
                            // one this TV cannot route.
                            probeRefusal = platform::Application::audioRefusalText(
                                snap.error, snap.audioCandidates);
                            beginEndSession(media::SessionOutcome::Failed,
                                            (snap.firstFrameSeen ? "Playback failed: "
                                                                 : "Cannot play: ") +
                                                probeRefusal);
                            break;
                        }
                    }
                }
                platform::frameSampleAddPhase(frameSample, platform::FramePhaseMetric::SessionTick,
                                              elapsedNs(sessionTickStart));
            }
            // Publish the session's immutable evidence once per frame through
            // the shared schema (nullable unknowns, no inferred facts).
            const auto evidenceAdoptStart = std::chrono::steady_clock::now();
            if (session) {
                const media::SessionSnapshot snap = session->snapshot();
                const player::PipelineStats stats = session->pipelineStats();
                const auto& route = session->route();
                if (snap.phase == media::SessionPhase::Terminal) {
                    surface.setVideoAspect(0, 0);
                } else if (route.width > 0 && route.height > 0) {
                    surface.setVideoAspect(route.width, route.height);
                }
                // A resume is observed only by a PLAYING callback that arrived
                // after it; an accepted Play is readiness, never transport.
                if (resumeCallbackBase && resumePending &&
                    stats.playingCallbacks != *resumeCallbackBase)
                    resumePending = false;
                if (debugProjectionEnabled) {
                    const bool due = lastEvidenceSerializeNs < 0 ||
                                     monoNs - lastEvidenceSerializeNs >= 50'000'000LL ||
                                     snap.phase == media::SessionPhase::Terminal ||
                                     snap.phase != lastEvidencePhase;
                    if (due) {
                        publishEvidence(snap, session->route(), stats, monoNs,
                                        liveEvidenceContext());
                        lastEvidenceSerializeNs = monoNs;
                        lastEvidencePhase = snap.phase;
                    }
                }
            }
            // Durable state first: a checkpoint is only resumable once its
            // result committed, so this frame's open decision reads the mirror
            // the worker actually committed.
            pumpState();
            // The browser reads only the committed library: Continue Watching
            // and the Detail resume facts follow what the worker persisted.
            if (library != appliedLibrary) {
                application->setLibrary(library);
                appliedLibrary = library;
            }
            platform::frameSampleAddPhase(frameSample, platform::FramePhaseMetric::StateAdoption,
                                          elapsedNs(evidenceAdoptStart));
            // Frame-owned input and open lifecycle: every physical and debug
            // key is applied here in one bounded FIFO order, and an attempt
            // starts only once the exported video plane exists.
            const platform::WindowState window{
                surface.exportedReady() && !surface.exportedWindowId().empty(),
                surface.exportedWindowId()};
            platform::recorder().frameHeartbeat(platform::FramePhase::CommandApply, frameIndex);
            const auto commandApplyStart = std::chrono::steady_clock::now();
            application->step(now, window);
            // Drain live renewal asks posted by the RangeAvio prefetch thread
            // (single-flight keyed by attempt + old grant generation).
            {
                std::deque<GrantRenewalAsk> asks;
                {
                    std::lock_guard<std::mutex> lock(grantRenewalMutex);
                    asks.swap(grantRenewalAsks);
                }
                for (const GrantRenewalAsk& ask : asks) {
                    if (ask.attempt != activeGrantAttemptId) continue;
                    bool requested = false;
                    if (application) {
                        requested = application->requestEtherGrantRenewal(
                            ask.binding, ask.attempt, ask.oldGeneration);
                    }
                    if (!requested) {
                        std::shared_ptr<player::RangeAvio::DirectPlayTransportControl> control;
                        {
                            std::lock_guard<std::mutex> lock(grantRenewalMutex);
                            if (activeGrantAttemptId == ask.attempt)
                                control = activeGrantControl;
                        }
                        if (control) {
                            control->submitRenewalFailure(
                                ask.attempt, ask.oldGeneration, "DIRECT_PLAY_UNAVAILABLE",
                                "live renewal request could not be queued");
                        }
                    }
                }
            }
            // Home Exit confirmation and the one-way PlatformClose: Back at
            // Home asks for confirmation, Cancel returns to the app/focus
            // intact, Confirm starts the single close exactly once.
            if (platformClose.state() == platform::CloseState::Running) {
                if (application->exitConfirmationPending()) {
                    platformClose.requestHomeExit();
                } else if (application->exitConfirmed()) {
                    platformClose.requestHomeExit();
                    platformClose.confirmHomeExit();
                }
            } else if (platformClose.state() == platform::CloseState::AwaitingConfirmation) {
                if (application->exitConfirmed())
                    platformClose.confirmHomeExit();
                else if (!application->exitConfirmationPending())
                    platformClose.cancelHomeExit();
            }
            if (platformClose.state() == platform::CloseState::Closing) {
                runPlatformShutdown();
                break; // break only after PlatformClose completed its cleanup
            }
            platform::frameSampleAddPhase(frameSample, platform::FramePhaseMetric::CommandApply,
                                          elapsedNs(commandApplyStart));
            // While the player owns the video plane the shell must not paint
            // over it: playback presents overlay-only.
            const auto renderStart = std::chrono::steady_clock::now();
            platform::recorder().frameHeartbeat(platform::FramePhase::Render, frameIndex);
            const unsigned atlasRevisionBefore =
                fontLoaded ? textEngine.atlas().revision() : 0;
            std::uint64_t drawRects = 0;
            std::uint64_t drawGlyphs = 0;
            if (application->snapshot().playerOwnsSurface) {
                // Playback clears fully transparent and paints only the chrome:
                // the exported video plane below this surface stays visible.
                const auto layoutStart = std::chrono::steady_clock::now();
                surface.setSubtitleLiftPx(application->subtitleLiftPx());
                const platform::ShellRuntime::RouteFrame overlay = application->overlayFrame(now);
                platform::frameSampleAddPhase(frameSample, platform::FramePhaseMetric::HudLayout,
                                              elapsedNs(layoutStart));
                drawRects += overlay.rectangles.size();
                drawGlyphs += overlay.glyphs.size();
                const auto drawStart = std::chrono::steady_clock::now();
                platform::crash::breadcrumb("main:renderPlayback");
                surface.renderFramePlayback(overlay.rectangles, overlay.glyphs);
                platform::frameSampleAddPhase(frameSample, platform::FramePhaseMetric::Render,
                                              elapsedNs(drawStart));
            } else {
                const auto layoutStart = std::chrono::steady_clock::now();
                const platform::ShellRuntime::RouteFrame frame =
                    application->paintFrame(now, ui::theme::surface());
                platform::frameSampleAddPhase(frameSample, platform::FramePhaseMetric::HudLayout,
                                              elapsedNs(layoutStart));
                drawRects += frame.rectangles.size();
                drawGlyphs += frame.glyphs.size();
                const auto drawStart = std::chrono::steady_clock::now();
                surface.renderFrame(frame.rectangles, frame.glyphs);
                platform::frameSampleAddPhase(frameSample, platform::FramePhaseMetric::Render,
                                              elapsedNs(drawStart));
            }
            if (subtitleOverlayVisible) drawRects += 1; // one subtitle quad
            if (fontLoaded && drawGlyphs > 0 &&
                textEngine.atlas().revision() != atlasRevisionBefore) {
                // Surfaces upload the whole sheet on a revision change; count
                // the bytes/ops this frame's render carried (duration is inside
                // render because Surface owns the GL call).
                const auto& sheet = textEngine.atlas().sheet();
                frameSample.uploadOps += 1;
                frameSample.uploadBytes +=
                    static_cast<std::uint64_t>(sheet.stride) * static_cast<std::uint64_t>(sheet.height);
                frameSample.hasUploads = true;
            }
            frameSample.drawRects = drawRects;
            frameSample.drawGlyphs = drawGlyphs;
            frameSample.hasDraw = true;
            evidenceDiag.renderMs.add(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                          std::chrono::steady_clock::now() - renderStart)
                                          .count());
            evidenceDiag.loopMs.add(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                        std::chrono::steady_clock::now() - frameStart)
                                        .count());
        } else {
            surface.renderFrame();
        }
        platform::recorder().frameHeartbeat(platform::FramePhase::Capture, frameIndex);
        const auto captureStart = std::chrono::steady_clock::now();
        server.serviceScreenshot(); // EGL-affine capture before swap
        platform::frameSampleAddPhase(frameSample, platform::FramePhaseMetric::Capture,
                                      elapsedNs(captureStart));
        platform::recorder().frameHeartbeat(platform::FramePhase::Swap, frameIndex);
        const auto swapStart = std::chrono::steady_clock::now();
        surface.presentFrame();
        const std::uint64_t swapElapsedNs = elapsedNs(swapStart);
        platform::frameSampleAddPhase(frameSample, platform::FramePhaseMetric::Swap,
                                      swapElapsedNs);
        if (surface.displayLost())
            platformClose.requestClose(platform::CloseReason::FatalDisplayLoss);
        if (platformClose.state() == platform::CloseState::Closing) {
            runPlatformShutdown();
            break; // PlatformClose called breakFrameLoop last, after orderly cleanup
        }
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
            // Sample the live lead whenever a valid presentation sample arrives:
            // the scheduler only records a minimum on acceptance, so starvation
            // that happens between feeds would otherwise be invisible.
            auto sampleLead = [&](player::StreamKind kind, int64_t presentationNs) {
                if (!spike.sched.hasAccepted(kind)) return;
                auto& sample = kind == player::StreamKind::Video ? spike.videoLead : spike.audioLead;
                const int64_t leadNs = spike.sched.acceptedEndNs(kind) - presentationNs;
                if (!sample.has || leadNs < sample.minNs) {
                    sample.minNs = leadNs;
                    sample.has = true;
                }
            };
            auto fail = [&](const std::string& why) {
                if (spike.stage == 4) return; // first failure is the diagnosis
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
                spike.videoLead = {};
                spike.audioLead = {}; // old-segment minima are stale after a seek
                spike.eosSent = false;
                spike.eosBlocked = false;
                spike.switchWindow.settle(); // old-position window no longer applies
                spike.sched.setPrerollEscape(false); // handoff.reset() below clears its escape too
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
                // After the flush: the pipeline keeps the pre-seek PTS until
                // the next FRAMEREADY, so only a sample past this frame count
                // is fresh (a backward seek would otherwise keep the old clock).
                spike.seekFrameBase = spike.pipe->stats().frameReady;
                // Post-seek baselines: the cumulative counters from the old
                // segment are not fresh progress, and the drain/EOS budget
                // restarts with the new position.
                spike.handoff.reset(monoNs(), spike.seekFrameBase,
                                    spike.videoQ.accepted() + spike.audioQ.accepted());
                const bool seeked = spike.demux.seekToNs(targetNs);
                if (seeked) spike.pipe->armSeek();
                spike.seekOk.store(flushed && seeked);
                server.logLine(std::string("spike: seek->") + std::to_string(targetNs) +
                               " flush=" + (flushed ? "ok" : "FAIL") + " demuxseek=" + (seeked ? "ok" : "FAIL"));
                std::cout << "silo-spike: seek target=" << targetNs << " flushed=" << flushed
                          << " seeked=" << seeked << std::endl;
                // A failed seek is aborted, not treated as a landing.
                return flushed && seeked;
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
            // One validated Feed shared by every submission path (mode
            // tryFeed, the bounded pump and the late-audio drain): route
            // invariant first, then the ABI call, overwrite experiment and
            // counters. Queue/scheduler bookkeeping stays with the caller.
            auto feedValidated = [&](const player::Packet& p) {
                player::FeedOutcome out;
                const int64_t startedNs = monoNs();
                if (p.kind == player::StreamKind::Audio &&
                    !player::packetBelongsToAudioRoute(spike.audioRoute, p)) {
                    fail("audio route invariant: fed stream " + std::to_string(p.streamIndex) +
                         " != active " + std::to_string(spike.audioRoute.streamIndex));
                    out.attempt = player::FeedAttempt::Failed;
                } else {
                    const auto r = spike.pipe->feed(p);
                    if (r == player::FeedResult::Ok) {
                        if (spike.mode == "overwrite" && p.data) {
                            // Lifetime experiment: destroy the submitted
                            // bytes right after Ok (simulates immediate
                            // buffer reuse). Retained mode never does this.
                            std::memset(const_cast<char*>(p.data->data()), 0xFF, p.data->size());
                            spike.overwritten++;
                        }
                        out.attempt = player::FeedAttempt::Accepted;
                        // Latch the qualifying acceptance at the packet, not
                        // at the later check: a following accepted packet
                        // outside the reprime window must not erase it.
                        if (p.kind == player::StreamKind::Audio)
                            spike.switchWindow.onAccepted(p.feedPtsNs());
                    } else if (r == player::FeedResult::BufferFull) {
                        spike.bufferFullRetries++;
                        out.attempt = player::FeedAttempt::Refused;
                    } else {
                        fail("feed error");
                        out.attempt = player::FeedAttempt::Failed;
                    }
                }
                out.elapsedNs = monoNs() - startedNs;
                spike.feedTiming.add(out.elapsedNs);
                return out;
            };
            auto tryFeed = [&](player::PacketQueue& q) {
                const player::Packet* head = q.head();
                if (!head) return;
                const player::FeedOutcome out = feedValidated(*head);
                if (out.attempt == player::FeedAttempt::Accepted) {
                    spike.sched.onAccepted(head->kind, *head);
                    q.popAccepted();
                } else if (out.attempt == player::FeedAttempt::Refused) {
                    spike.sched.onBufferFull(head->kind, monoNs());
                }
                // Refused: retain head, retry next loop. Failed: fail() recorded.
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
                    bool routeBlocked = false;
                    if (spike.mode == "transcode" && a) { // Kodi parity: declare AC3, feed transcoded
                        const bool tc = spike.transcoder.open(a->codecName, a->sampleRate, a->channels);
                        if (tc) softwareWire = "AC3";
                        server.logLine(std::string("spike: transcode open=") + (tc ? "ok" : "FAILED") +
                                       " src=" + a->codecName);
                        if (!tc) { // fail fast: a declared AC3 route with no encoder is unusable
                            fail("audio transcoder init failed for " + a->codecName);
                            routeBlocked = true;
                        }
                    }
                    // One effective route (wire codec + options describing it)
                    // for Load, late attach and switch.
                    spike.audioRoute = a ? effectiveAudioRoute(*a, softwareWire)
                                         : player::makeAudioRoute(-1, "", "", softwareWire);
                    if ((spike.mode == "noaudio" || spike.mode == "lateaudio") && a) {
                        // experiment: audio present in file, undeclared at Load
                        spike.audioRoute.wireCodec.clear();
                    }
                    // Publish the active track for every attached route.
                    spike.activeAudio.store(spike.audioRoute.attached() ? spike.audioRoute.streamIndex : -1);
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
                    } else if (routeBlocked) {
                        // fail() already recorded the transcoder init failure.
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
                            spike.handoff.reset(monoNs());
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
                // Only a valid sample from AFTER the last seek reaches the
                // scheduler: the pipeline keeps the pre-seek PTS until the
                // next FRAMEREADY, and a stale sample would defeat the
                // feed-ahead horizon after a backward seek.
                const bool freshPresentation = st.frameReady > spike.seekFrameBase && st.hasPresentationPts;
                if (freshPresentation) {
                    spike.sched.onPresentation(st.presentationPtsNs);
                    sampleLead(player::StreamKind::Video, st.presentationPtsNs);
                    sampleLead(player::StreamKind::Audio, st.presentationPtsNs);
                }
                renderCueOverlay(freshPresentation ? st.presentationPtsNs : -1);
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
                            spike.activeAudio.store(route.streamIndex);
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
                        spike.pendingTranscoded.clear();
                        // A rejected VIDEO packet is still part of the retained
                        // video continuity (the demux seek must not re-read it
                        // as a duplicate); rejected audio is the old track.
                        if (spike.hasPendingPkt && spike.pendingPkt.kind == player::StreamKind::Audio)
                            spike.hasPendingPkt = false;
                        spike.demux.selectAudioStream(spike.secondAudioIndex);
                        spike.audioIndex = spike.secondAudioIndex;
                        spike.audioRoute = route;
                        spike.activeAudio.store(spike.secondAudioIndex);
                        // Reprime the DEMUX near presentation, not just the
                        // scheduler clock: after read-ahead the target
                        // track's packets around the current position were
                        // already consumed or filtered out, so without a seek
                        // the switch could only observe packets far ahead (or
                        // none before EOF). Re-read video is deduplicated in
                        // decode order, and target audio far before the
                        // reprime point is skipped (SwitchReprimeWindow).
                        const int64_t reprimeNs =
                            freshPresentation
                                ? std::max<int64_t>(0, st.presentationPtsNs)
                                : (spike.sched.hasAccepted(player::StreamKind::Video)
                                       ? std::max<int64_t>(0, spike.sched.acceptedEndNs(player::StreamKind::Video))
                                       : 0);
                        if (!spike.demux.seekToNs(reprimeNs)) {
                            fail("audio switch: demux reprime failed at " + std::to_string(reprimeNs));
                            ok = false;
                        } else {
                            // The re-read video is deduplicated in decode order
                            // for the fed track only (queued packets stay queued once).
                            spike.demux.armVideoDedupe(spike.videoIndex);
                            spike.switchWindow.arm(reprimeNs);
                            // The old track's accepted-media state is invalid:
                            // the new one reprimes from the presentation point.
                            spike.sched.onStreamReprime(player::StreamKind::Audio, reprimeNs);
                            spike.audioLead = {}; // the old track's lead samples are stale
                            server.logLine("spike: audio switch reprime demux at " +
                                           std::to_string(reprimeNs));
                        }
                    }
                    if (ok) {
                        spike.switchAcceptedBase = spike.audioQ.accepted();
                        spike.switched.store(true);
                        server.logLine("spike: audio switch dispatched source=" + route.sourceCodec +
                                       " wire=" + route.wireCodec + " (queue flushed, selection flipped; awaiting target packets)");
                    } else if (spike.stage != 4) {
                        server.logLine("spike: audio switch FAILED (selection unchanged, retrying)");
                    }
                    std::cout << "silo-spike: audio switch -> " << ok << std::endl;
                }
                if (spike.mode == "seek" && !spike.seekDone.load() && st.frameReady >= 3) {
                    spike.seekDone.store(true);
                    spike.framesAtSeek = st.frameReady;
                    // A new seek sequence: samples from before it prove nothing.
                    spike.seekLanding.reset();
                    if (!doSeek(1200000000LL) && spike.stage == 1) fail("seek failed");
                } else if (spike.mode == "seek" && spike.seekDone.load() && !spike.seek2Done.load() &&
                           freshPresentation && st.frameReady >= spike.framesAtSeek + 3) {
                    // Seek two only after the pipeline delivered frames from
                    // the seek-one segment (a stale pre-seek callback cannot
                    // trigger it). Those frames are seek 1's landing proof.
                    spike.seekLanding.markSeek1();
                    spike.seek2Done.store(true);
                    if (!doSeek(300000000LL) && spike.stage == 1) fail("seek2 failed");
                }
                // Fill queues from demux until full/EOF (bounded). A packet
                // rejected by the queue is retained and retried; memory is
                // bounded here, feed-ahead pacing lives in the scheduler.
                while (!spike.demux.eof() && spike.stage == 1) {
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
                    const int64_t demuxStartedNs = monoNs();
                    const bool readOk = spike.demux.readNext(pkt);
                    spike.demuxTiming.add(monoNs() - demuxStartedNs);
                    // The switch repositions the demuxer; if re-read video cannot
                    // be proven past the old read position (no file position and no
                    // dts), it was dropped instead of duplicated. Reject the
                    // reprime explicitly instead of playing an ambiguous timeline.
                    if (spike.demux.dedupeAmbiguous()) {
                        fail("audio switch: ambiguous video reprime (no position/dts)");
                        break;
                    }
                    if (!readOk) {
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
                    // The ABI only understands video/audio: unknown and data
                    // packets must never reach it as esData=0 in audioQ.
                    if (pkt.kind != player::StreamKind::Video &&
                        pkt.kind != player::StreamKind::Audio)
                        continue;
                    if (pkt.kind == player::StreamKind::Audio && spike.switchWindow.armed() &&
                        spike.switchWindow.staleAudio(
                            pkt.feedPtsNs() + std::max<int64_t>(0, pkt.durationNs))) {
                        // Re-read from the backward keyframe: target audio well
                        // before the reprime point cannot prove the switch.
                        continue;
                    }
                    if (pkt.kind == player::StreamKind::Video && spike.seekLogTargetNs >= 0) {
                        server.logLine("spike: post-seek first video pkt ptsNs=" + std::to_string(pkt.ptsNs) +
                                       " feedPtsNs=" + std::to_string(pkt.feedPtsNs()) +
                                       " targetNs=" + std::to_string(spike.seekLogTargetNs));
                        spike.seekLogTargetNs = -1;
                    }
                    if (spike.audioRoute.softwareOutput && pkt.kind == player::StreamKind::Audio) {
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
                } else if (spike.stage == 1 && spike.mode == "lateaudio" && !spike.lateAudioOk.load()) {
                    // Pre-attach audio is not feedable: bounded pump over video only.
                    player::PacketQueue noAudio;
                    spike.sched.pump(monoNs(), spike.videoQ, noAudio,
                                     [&](player::FeedChoice, const player::Packet& p) {
                                         return feedValidated(p);
                                     });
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
                } else if (spike.stage == 1) {
                    // Bounded multi-packet pump: per-stream lead targets,
                    // video setup before dependent audio, decode order per
                    // stream, per-stream backoff on BufferFull. Work per wake
                    // is capped by attempts and elapsed time. Attached late
                    // audio takes this same path (no one-packet-per-UI drain).
                    spike.sched.pump(monoNs(), spike.videoQ, spike.audioQ,
                                     [&](player::FeedChoice, const player::Packet& p) {
                                         return feedValidated(p);
                                     });
                    const int64_t waitNs =
                        spike.sched.nextWakeDelayNs(monoNs(), spike.videoQ, spike.audioQ);
                    spike.nextWaitMs = (int)std::min<int64_t>((waitNs + 999999) / 1000000, 16);
                }
                // Bounded progress watchdog. Before the first frame the
                // feed-ahead horizon can stop feeding before drain; escape it
                // for a bounded window. The first-frame deadline is absolute:
                // accepted packets keep resetting the no-progress idle time,
                // so they must not be able to defer the preroll decision.
                if (spike.stage == 1) {
                    const uint64_t accepted = spike.videoQ.accepted() + spike.audioQ.accepted();
                    const player::WatchdogAction action =
                        spike.handoff.feedTick(monoNs(), st.loaded, st.frameReady, accepted);
                    if (action == player::WatchdogAction::PrerollEscape)
                        server.logLine("spike: no first frame by deadline; controlled preroll escape");
                    else if (action == player::WatchdogAction::Fail)
                        fail("no playback progress (no frame or accepted packet)");
                    // Mirror the watchdog's actual escape state instead of
                    // clearing on a cumulative frame count: pre-seek frames
                    // would otherwise cancel the escape after one pump.
                    spike.sched.setPrerollEscape(spike.handoff.prerollEscape());
                }
                // Switch success needs an accepted TARGET packet, not just a
                // successful changeAudioCodec() dispatch.
                if (spike.switched.load() && !spike.switchOk.load()) {
                    if (spike.audioQ.accepted() > spike.switchAcceptedBase &&
                        spike.switchWindow.qualifyingAccepted()) {
                        spike.switchOk.store(true);
                        spike.switchWindow.settle();
                        server.logLine("spike: audio switch target accepted packets=" +
                                       std::to_string(spike.audioQ.accepted() - spike.switchAcceptedBase));
                    } else if (spike.demux.eof() && spike.audioQ.empty()) {
                        // Dispatch alone is not a switch: without one accepted
                        // target packet the mode must fail, not report done.
                        if (!spike.switchNoTargetLogged) {
                            spike.switchNoTargetLogged = true;
                            server.logLine("spike: audio switch no target packets accepted");
                        }
                        fail("audio switch: no target packet accepted");
                    }
                }
                if (spike.stage == 1 && spike.demux.eof() && spike.videoQ.empty() &&
                    (spike.mode == "noaudio" || spike.mode == "declonly" || (spike.mode == "lateaudio" && !spike.lateAudioOk.load()) || spike.audioQ.empty()) &&
                    (spike.mode != "switch" || spike.switchOk.load())) {
                    spike.stage = 2;
                    spike.stageAt = std::chrono::steady_clock::now();
                    spike.handoff.enterDrain(); // drain/EOS timeout owns the run now
                    spike.sched.setPrerollEscape(false); // the watchdog no longer owns it
                    server.logLine("spike: all packets accepted, draining mode=" + spike.mode + " overwritten=" + std::to_string(spike.overwritten) + " bufferFullRetries=" + std::to_string(spike.bufferFullRetries));
                } else if (spike.stage == 1 && spike.mode == "switch" && !spike.switchOk.load() &&
                           spike.demux.eof() && spike.videoQ.empty() && spike.audioQ.empty()) {
                    // Every switch-mode exit needs an accepted TARGET packet.
                    fail("audio switch: no target packet accepted");
                }
            } else if (spike.stage == 2) { // drain then EOS/unload
                const auto st = spike.pipe->stats();
                // Same freshness rule as stage 1: only post-seek samples.
                if (st.frameReady > spike.seekFrameBase && st.hasPresentationPts) {
                    spike.sched.onPresentation(st.presentationPtsNs);
                    sampleLead(player::StreamKind::Video, st.presentationPtsNs);
                    sampleLead(player::StreamKind::Audio, st.presentationPtsNs);
                }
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
                            spike.activeAudio.store(route.streamIndex);
                            spike.lateAudioOk.store(true);
                            server.logLine("spike: lateAudio attach ok in drain source=" + route.sourceCodec +
                                           " wire=" + route.wireCodec);
                        }
                    }
                }
                if (spike.mode == "lateaudio" && spike.lateAudioOk.load()) {
                    // Same bounded pump as the normal path: no unbounded burst.
                    spike.sched.pump(monoNs(), spike.videoQ, spike.audioQ,
                                     [&](player::FeedChoice, const player::Packet& p) {
                                         return feedValidated(p);
                                     });
                }
                renderCueOverlay(st.frameReady > spike.seekFrameBase && st.hasPresentationPts
                                     ? st.presentationPtsNs : -1);
                // Seek-mode sequencing: post-seek frames trickle in only
                // during drain (all packets were feed-ahead accepted before
                // seek 1, stage 1 exits at once). Once the seek-1 landing
                // PTS is observed, fire seek 2 from here and re-enter feed.
                // EOS is never dispatched while a required seek is still
                // pending: an early EOS would suppress it permanently yet
                // still permit `done`. Dispatch is not landing: seek 2 must
                // also present a fresh frame (bounded by the timeout below).
                const bool freshPresentation =
                    st.frameReady > spike.seekFrameBase && st.hasPresentationPts;
                // Latch each landing in its own segment. A seek-2 sample (e.g.
                // 333 ms) can never un-prove seek 1, and seek 2 is only
                // observed once it was dispatched (its baseline moved).
                spike.seekLanding.observeSeek1(freshPresentation, st.presentationPtsNs,
                                               1000000000LL);
                if (spike.seek2Done.load()) spike.seekLanding.observeSeek2(freshPresentation);
                const player::SeekDrainAction seekAction = player::seekDrainAction(
                    spike.mode == "seek", spike.seekDone.load(), spike.seek2Done.load(),
                    spike.seekLanding.seek1Landed(), spike.seekLanding.seek2Landed());
                if (seekAction == player::SeekDrainAction::FireSeek2) {
                    // Fresh presentation only: the pipeline keeps the pre-seek
                    // PTS until the next FRAMEREADY, and that stale sample is
                    // already past the landing threshold.
                    spike.seek2Done.store(true);
                    server.logLine("spike: seek2 from drain stage");
                    if (doSeek(300000000LL)) {
                        spike.stage = 1;
                        spike.stageAt = std::chrono::steady_clock::now();
                    } else if (spike.stage == 2) {
                        fail("seek2 failed");
                    }
                } else if (seekAction == player::SeekDrainAction::WaitSeek2) {
                    // Bounded failure instead of an EOS that skips a required
                    // seek. Seek 1 can only be dispatched from the feed stage.
                    if (!spike.seekDone.load())
                        fail("seek never dispatched");
                    else if (msSince(spike.stageAt) > 10000)
                        fail(spike.seek2Done.load() ? "seek2 landing timeout"
                                                    : "seek1 landing timeout");
                } else if (!spike.eosSent) {
                    // Request-before-call bookkeeping lives in the adapter
                    // (pushEos reserves the request before the ABI call), so
                    // a stale ENDOFSTREAM can never satisfy this request.
                    if (spike.mode == "switch" && !spike.switchOk.load()) {
                        fail("audio switch: no target packet accepted");
                    } else if (spike.videoQ.empty() && spike.audioQ.empty()) {
                        const player::PipelineStats fresh = spike.pipe->stats();
                        bool blocked = fresh.eosRearmBlocked;
                        if (!blocked) {
                            const uint64_t abiBefore = fresh.eosAbiCalls;
                            const bool eosOk = spike.pipe->pushEos();
                            if (eosOk) {
                                spike.eosSent = true;
                                spike.eosRequestedAt = std::chrono::steady_clock::now();
                            } else {
                                // Classify by whether the firmware was called:
                                // a fence refusal is not an ABI retry.
                                const bool abiInvoked =
                                    spike.pipe->stats().eosAbiCalls != abiBefore;
                                blocked = !abiInvoked;
                                if (spike.handoff.onPushFailed(abiInvoked) ==
                                    player::EosDrainPolicy::Action::Fail) {
                                    fail("pushEos failed");
                                }
                            }
                            server.logLine(std::string("spike: eos requested ok=") + (eosOk ? "1" : "0"));
                        }
                        if (blocked) {
                            // A callback from the prior generation may still
                            // arrive; arming now would let it settle this
                            // request. This bounded wait is separate from the
                            // ABI retry budget.
                            if (!spike.eosBlocked) {
                                spike.eosBlocked = true;
                                spike.eosBlockedAt = std::chrono::steady_clock::now();
                            }
                            const int64_t blockedForNs = msSince(spike.eosBlockedAt) * 1000000LL;
                            if (spike.handoff.drainTick(true, blockedForNs) ==
                                player::EosDrainPolicy::Action::FailQuiescence) {
                                fail(std::string("EOS rearm blocked (") +
                                     (fresh.eosHardFenced
                                          ? "settled callback may duplicate; only unload proves quiescence"
                                          : "prior callback not quiesced") + ")");
                            }
                        } else {
                            spike.eosBlocked = false;
                        }
                    } else if (msSince(spike.stageAt) > 15000) {
                        fail("media drain timeout");
                    }
                } else if (st.eosSettled) {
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
        const auto bottomPublishStart = std::chrono::steady_clock::now();
        if (debugProjectionEnabled && server.running()) {
            const int64_t publishNowNs =
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now().time_since_epoch())
                    .count();
            DebugPublishKey key = captureDebugKey();
            const bool changed = !haveDebugKey || !(key == lastDebugKey);
            if (changed || lastDebugPublishNs < 0 ||
                publishNowNs - lastDebugPublishNs >= 100'000'000LL) {
                server.publishState(buildState());
                lastDebugKey = std::move(key);
                haveDebugKey = true;
                lastDebugPublishNs = publishNowNs;
            }
        }
        platform::frameSampleAddPhase(frameSample, platform::FramePhaseMetric::DiagnosticsPublish,
                                      elapsedNs(bottomPublishStart));
        // Scene id is an enum from the already-published frame snapshot; no
        // strings are built on the frame thread.
        platform::FrameScene scene = platform::FrameScene::Unknown;
        if (spike.active) {
            scene = platform::FrameScene::Spike;
        } else if (application) {
            const debugapi::State& st = application->snapshot().state;
            static bool wasInImeRoute = false;
            const bool inImeRoute =
                ((st.route == "search" || st.route == "ether-settings") &&
                 !application->snapshot().playerOwnsSurface);
            if (!wasInImeRoute && inImeRoute && st.route == "search" && liveShell) {
                // Arm Wayland text_model (without popping VKB) so Magic Remote
                // voice dictation works immediately on Search.
                surface.syncImeState(true, false, liveShell->activeImeText());
            } else if (wasInImeRoute && !inImeRoute) {
                surface.deactivateIme();
            }
            wasInImeRoute = inImeRoute;
            if (st.route == "home") {
                scene = st.rails.empty() ? platform::FrameScene::EmptyHome
                                         : platform::FrameScene::Rail;
            } else if (st.route == "sources") {
                scene = platform::FrameScene::Sources;
            } else if (st.route == "detail") {
                scene = platform::FrameScene::Detail;
            } else if (st.route == "search") {
                scene = platform::FrameScene::Search;
            } else if (st.route == "add-source") {
                scene = platform::FrameScene::AddSource;
            } else if (st.route == "player" || application->snapshot().playerOwnsSurface) {
                if (st.ui.hudMenu == "chapters") {
                    scene = platform::FrameScene::Chapters;
                } else if (st.ui.hudMenu == "audio" || st.ui.hudMenu == "subtitles") {
                    scene = platform::FrameScene::TrackList;
                } else if (st.ui.hudVisible) {
                    scene = platform::FrameScene::Hud;
                } else if (subtitleOverlayVisible && subtitleOverlayArea > 0 &&
                           static_cast<std::int64_t>(subtitleOverlayArea) * 8 >=
                               static_cast<std::int64_t>(surface.width()) * surface.height()) {
                    scene = platform::FrameScene::DenseAss;
                } else {
                    scene = platform::FrameScene::FilmHudHidden;
                }
            }
        }
        frameSample.scene = scene;
        platform::frameMetrics().record(frameSample);
        if (frameIndex % kFrameBudgetPublishFrames == 0) {
            platform::frameMetrics().publish(true);
            if (session) {
                const media::SessionSnapshot snap = session->snapshot();
                char mbuf[256];
                std::snprintf(mbuf, sizeof(mbuf),
                              "item=%s att=%llu phase=%d v=%d a=%d pos=%llds/%llds hold=%d underruns=%llu bufV=%lldKB fedV=%llu fedA=%llu ref=%llu",
                              snap.directPlay.itemId.empty() ? "local" : snap.directPlay.itemId.c_str(),
                              static_cast<unsigned long long>(snap.attempt),
                              static_cast<int>(snap.phase),
                              snap.videoStream, snap.audioStream,
                              static_cast<long long>(snap.positionNs / 1000000000LL),
                              static_cast<long long>(snap.durationNs / 1000000000LL),
                              static_cast<int>(snap.holdReason),
                              static_cast<unsigned long long>(snap.underruns),
                              static_cast<long long>(snap.bufferedVideoBytes / 1024),
                              static_cast<unsigned long long>(snap.fedVideo),
                              static_cast<unsigned long long>(snap.fedAudio),
                              static_cast<unsigned long long>(snap.refused));
                platform::crash::setMediaContext(mbuf);
            } else {
                platform::crash::setMediaContext({});
            }
            platform::crash::updateSessionHeartbeat(false);
        }
    }
#endif
    platform::crash::endSession();
#ifdef TARGET_WEBOS
    if (platformClose.terminalExitRequired()) {
        // Bounded terminal-exit policy: an owning worker missed the deadline,
        // so its owned objects must NOT be destroyed by stack unwinding while
        // it may still touch them. Recorded incomplete cleanup is in the event
        // history; exit without running those destructors.
        platform::recorder().flush();
        ::_exit(platformClose.terminalExitCode());
    }
#endif
    return 0;
}
