#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>

#include "player/packet_queue.hpp"
#include "player/pipeline_adapter.hpp"

#ifdef TARGET_WEBOS
typedef struct _GstElement GstElement;
#endif

namespace player {

struct EarcCapabilitySnapshot {
    bool probed = false;
    bool hwOk = false;
    bool ctlOk = false;
    bool ipcOk = false;
    bool gstSinkOk = false;
    bool eARCActive = false;
    bool digitalPassThrough = false;
    bool supportsTrueHD = false;
    bool supportsDTSHDMA = false;
    bool supportsEAC3 = false;
    bool supportsAC3 = false;
    bool supportsDTS = false;
    std::string arcActivation;
    std::string soundOutputDigital;
    std::string formatsCsv;
};

struct EarcBypassStats {
    std::string state = "off"; // off | waiting-attach | waiting-segment | waiting-passthrough | active | error
    std::string reason;
    std::uint64_t buffersPushed = 0;
    std::uint64_t probeBuffers = 0;
    unsigned int rate = 0;
    unsigned int channels = 0;
    unsigned int converterUid = 0;
    bool isMixed = true;
    bool umiRegistered = false;
    bool videoStartedReported = false;
};

// Initializes webOS Luna subscriptions for eARC state + Digital Sound Output
// and probes the hardware prerequisites (ALSA mixer control, audio_uimc IPC,
// and GStreamer audiosink pcm-multi-ch). Safe to call multiple times.
void initEarcCapabilities();

// True when the TV has active eARC + Pass Through + receiver TrueHD support
// AND the required LG kernel/GStreamer audio bypass interfaces.
bool earcTrueHdAvailable();

// Human-readable reason why earcTrueHdAvailable() is false (empty when true).
std::string earcTrueHdUnavailableReason();

EarcCapabilitySnapshot earcCapabilitySnapshot();

// Unit-test hook for host builds (std::nullopt restores default behavior).
void setEarcTrueHdTestOverride(std::optional<bool> available);

// Runs LG's GStreamer `appsrc ! audiosink` on AMIXER port 4 synchronized to
// Starfish's pipeline clock & base time for lossless Dolby TrueHD (Atmos)
// eARC passthrough while Starfish decodes video-only (including DV P7 FEL).
class EarcAudioBypass {
public:
    explicit EarcAudioBypass(bool immersiveAtmos);
    ~EarcAudioBypass();

    EarcAudioBypass(const EarcAudioBypass&) = delete;
    EarcAudioBypass& operator=(const EarcAudioBypass&) = delete;

#ifdef TARGET_WEBOS
    void attach(GstElement* starfishPipeline, GstElement* videoSink, const char* mediaId);
#endif
    bool isAttached() const;

    void setPlaying(bool playing);
    void onVideoStarted();
    void sync();
    void flush();
    FeedResult addPacket(const Packet& packet);
    void shutdown();

    EarcBypassStats stats() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace player
