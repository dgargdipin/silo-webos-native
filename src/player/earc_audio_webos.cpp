#include "player/earc_audio_webos.hpp"

#include "player/truehd_mat_packer.hpp"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>

#ifdef TARGET_WEBOS
#include <algorithm>
#include <array>
#include <charconv>
#include <filesystem>
#include <set>

#include <dlfcn.h>
#include <fcntl.h>
#include <gst/gst.h>
#include <nlohmann/json.hpp>
#include <sound/asound.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <webos-helpers/libhelpers.h>
#endif

namespace player {
namespace {

std::mutex gOverrideMu;
std::optional<bool> gTestOverride;

#ifdef TARGET_WEBOS

constexpr const char* kControlDevice = "/dev/snd/controlC0";
constexpr const char* kIpcDevice = "/dev/lg/audio_uimc";
constexpr unsigned int kMixerPort = 4;
constexpr const char* kEarcOutputType = "Sndout EARC Outputtype";
constexpr long kEarcCodecPcm = 1;
constexpr long kEarcMixAll = 1;
constexpr std::uint32_t kPcmCvtSetAllFmt = 0x50020020u;
constexpr std::uint32_t kIpcCommand = 1u;
constexpr const char* kWireOrder = "ch-mapping-lfe-c";
constexpr int kAcmod71 = 3;

struct IpcHeader {
    std::uint32_t command{0};
    std::uint32_t identifier{0};
    std::uint32_t sender{0};
    std::uint32_t action{0};
    std::uint32_t option{0};
    std::uint32_t target{0};
    std::uint32_t event{0};
    std::uint32_t length{0};
};

struct ConverterMessage {
    IpcHeader header;
    std::array<std::uint32_t, 8> format;
};

struct IpcRequest {
    std::int32_t timeout{0};
    std::uint32_t length{0};
    std::uint64_t message{0};
};

constexpr unsigned long kUimcIpcWrite = _IOW('M', 2, IpcRequest);

struct EventApi {
    explicit EventApi(void* caller) {
        Dl_info info{};
        void* library =
            dladdr(caller, &info) ? dlopen(info.dli_fname, RTLD_LAZY | RTLD_NOLOAD) : nullptr;
        const auto resolve = [library](const char* name) {
            void* sym = library ? dlsym(library, name) : nullptr;
            return sym ? sym : dlsym(RTLD_NEXT, name);
        };
        push = reinterpret_cast<decltype(push)>(resolve("module_appsrc_push_event"));
        getBool = reinterpret_cast<decltype(getBool)>(resolve("aud_event_value_get_bool"));
        setBool = reinterpret_cast<decltype(setBool)>(resolve("aud_event_value_set_bool"));
        getInt = reinterpret_cast<decltype(getInt)>(resolve("aud_event_value_get_int"));
        setInt = reinterpret_cast<decltype(setInt)>(resolve("aud_event_value_set_int"));
    }

    int (*push)(void*, void*){nullptr};
    bool (*getBool)(void*, const char*, bool){nullptr};
    void (*setBool)(void*, const char*, bool){nullptr};
    int (*getInt)(void*, const char*, int){nullptr};
    void (*setInt)(void*, const char*, int){nullptr};
};

std::optional<std::array<long, 5>> outputTypeIoctl(int fd, unsigned long request,
                                                   std::array<long, 5> values = {}) {
    if (fd < 0) return std::nullopt;
    snd_ctl_elem_value value{};
    value.id.iface = SNDRV_CTL_ELEM_IFACE_MIXER;
    std::strncpy(reinterpret_cast<char*>(value.id.name), kEarcOutputType,
                 sizeof(value.id.name) - 1);
    for (std::size_t i = 0; i < values.size(); ++i) value.value.integer.value[i] = values[i];
    if (ioctl(fd, request, &value) < 0) return std::nullopt;
    for (std::size_t i = 0; i < values.size(); ++i) values[i] = value.value.integer.value[i];
    return values;
}

void callAudioLuna(const char* method, const std::string& payload) {
    HContext ctx{};
    ctx.pub = 1;
    const std::string uri = std::string("luna://com.webos.service.audio/") + method;
    if (HLunaServiceCall(uri.c_str(), payload.c_str(), &ctx) != 0) {
        std::fprintf(stderr, "silo-earc: Luna %s failed\n", method);
    }
}

std::set<unsigned int> listAudioConverters() {
    std::set<unsigned int> uids;
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator("/proc/aaudio/instances", ec)) {
        const std::filesystem::path target = std::filesystem::read_symlink(entry.path(), ec);
        if (ec) continue;
        bool isSrcBin = false;
        for (const auto& part : target) {
            if (part == "srcbin") {
                isSrcBin = true;
                break;
            }
        }
        if (!isSrcBin) continue;
        const std::string name = entry.path().filename().string();
        unsigned int uid = 0;
        if (std::from_chars(name.data(), name.data() + name.size(), uid, 16).ec == std::errc()) {
            uids.insert(uid);
        }
    }
    return uids;
}

void configureAudioConverter(int fd, unsigned int uid, unsigned int rate, unsigned int channels,
                             unsigned int bits) {
    if (fd < 0 || uid == 0) return;
    ConverterMessage msg{};
    msg.header.command = kPcmCvtSetAllFmt;
    msg.header.action = kIpcCommand;
    msg.header.target = uid;
    msg.header.length = sizeof(ConverterMessage::format);
    msg.format = {rate, channels, bits, 0, 0, rate, channels, bits};

    IpcRequest req{};
    req.length = sizeof(ConverterMessage::format);
    req.message = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(&msg));
    if (ioctl(fd, kUimcIpcWrite, &req) < 0) {
        std::fprintf(stderr, "silo-earc: UIMC_IPC_WRITE failed for converter %08x\n", uid);
    }
}

struct EarcCapState {
    std::mutex mu;
    bool initialized = false;
    EarcCapabilitySnapshot snap;
    HContext arcCtx{};
    HContext soundCtx{};
};

EarcCapState& capState() {
    static EarcCapState state;
    return state;
}

std::string umiMixerFragment() {
    return "\"source\":\"AMIXER\",\"sourcePort\":" + std::to_string(kMixerPort) +
           ",\"sink\":\"MAIN\"";
}

constexpr const char* kUmiAttributeFragment =
    "\"pipelineAttribute\":{\"sourceType\":\"MEDIA\",\"sourceAttribute\":\"MEDIA\","
    "\"playFormatType\":\"media\"}";

#endif // TARGET_WEBOS

} // namespace

#ifdef TARGET_WEBOS
// Exported for LG audiosink interposition (-rdynamic): fixes passthrough PCM
// sample rate and 7.1 acmod announcements (Kodi PR #30556).
extern "C" int module_appsrc_push_event(void* source, void* event) {
    static const EventApi api(__builtin_return_address(0));
    if (!api.push) return -1;
    if (api.getBool && api.setBool && api.getInt && api.setInt &&
        api.getBool(event, kWireOrder, false)) {
        api.setBool(event, kWireOrder, false);
        api.setInt(event, "data-rate", api.getInt(event, "rate", 0));
        if (api.getInt(event, "channels", 0) == 8) api.setInt(event, "acmod", kAcmod71);
    }
    return api.push(source, event);
}
#endif

void setEarcTrueHdTestOverride(std::optional<bool> available) {
    std::lock_guard<std::mutex> lock(gOverrideMu);
    gTestOverride = available;
}

void initEarcCapabilities() {
#ifdef TARGET_WEBOS
    auto& st = capState();
    {
        std::lock_guard<std::mutex> lock(st.mu);
        if (st.initialized) return;
        st.initialized = true;
    }

    // 1. Hardware & GStreamer prerequisite probe (one-time).
    bool ctlOk = false;
    {
        const int fd = open(kControlDevice, O_RDWR | O_CLOEXEC);
        if (fd >= 0) {
            ctlOk = outputTypeIoctl(fd, SNDRV_CTL_IOCTL_ELEM_READ).has_value();
            close(fd);
        }
    }
    const bool ipcOk = (access(kIpcDevice, R_OK | W_OK) == 0);
    bool gstSinkOk = false;
    if (gst_init_check(nullptr, nullptr, nullptr)) {
        if (GstElement* sink = gst_element_factory_make("audiosink", nullptr)) {
            gstSinkOk =
                g_object_class_find_property(G_OBJECT_GET_CLASS(sink), "pcm-bypass") != nullptr &&
                g_object_class_find_property(G_OBJECT_GET_CLASS(sink), "pcm-multi-ch") != nullptr;
            gst_object_unref(sink);
        }
    }
    {
        std::lock_guard<std::mutex> lock(st.mu);
        st.snap.probed = true;
        st.snap.ctlOk = ctlOk;
        st.snap.ipcOk = ipcOk;
        st.snap.gstSinkOk = gstSinkOk;
        st.snap.hwOk = ctlOk && ipcOk && gstSinkOk;
    }
    std::fprintf(stderr, "silo-earc: probe hwOk=%d (ctl=%d ipc=%d gstSink=%d)\n",
                 int(ctlOk && ipcOk && gstSinkOk), int(ctlOk), int(ipcOk), int(gstSinkOk));

    // 2. Subscribe to ARC / eARC controller state + receiver SAD formats.
    st.arcCtx = {};
    st.arcCtx.pub = 1;
    st.arcCtx.multiple = 1;
    st.arcCtx.callback = [](LSHandle*, LSMessage* msg, void*) -> bool {
        const char* raw = HLunaServiceMessage(msg);
        if (!raw) return true;
        const auto parsed = nlohmann::json::parse(raw, nullptr, false);
        if (!parsed.is_object()) return true;

        const std::string activation = parsed.value("arcActivation", std::string());
        const bool earcActive = (activation == "eARC");
        bool thd = false, dtshd = false, eac3 = false, ac3 = false, dts = false;
        std::string formats;
        if (earcActive && parsed.contains("advancedEarcCapability") &&
            parsed["advancedEarcCapability"].is_array()) {
            for (const auto& sad : parsed["advancedEarcCapability"]) {
                if (!sad.is_object()) continue;
                const std::string type = sad.value("audioCodingType", std::string());
                if (type.empty()) continue;
                if (!formats.empty()) formats += ",";
                formats += type;
                if (type == "TrueHD") thd = true;
                else if (type == "DTSHD_MA") dtshd = true;
                else if (type == "DD+") eac3 = true;
                else if (type == "DD") ac3 = true;
                else if (type == "DTS") dts = true;
            }
        }
        {
            std::lock_guard<std::mutex> lock(capState().mu);
            auto& s = capState().snap;
            s.arcActivation = activation;
            s.eARCActive = earcActive;
            s.supportsTrueHD = thd;
            s.supportsDTSHDMA = dtshd;
            s.supportsEAC3 = eac3;
            s.supportsAC3 = ac3;
            s.supportsDTS = dts;
            s.formatsCsv = formats;
        }
        std::fprintf(stderr, "silo-earc: arcActivation=%s truehd=%d formats=[%s]\n",
                     activation.c_str(), int(thd), formats.c_str());
        return true;
    };
    if (HLunaServiceCall("luna://com.webos.service.arccontroller/getARCState",
                         R"({"subscribe":true})", &st.arcCtx) != 0) {
        std::fprintf(stderr, "silo-earc: getARCState subscribe failed\n");
    }

    // 3. Subscribe to Digital Sound Output setting (must be "passThrough").
    st.soundCtx = {};
    st.soundCtx.pub = 1;
    st.soundCtx.multiple = 1;
    st.soundCtx.callback = [](LSHandle*, LSMessage* msg, void*) -> bool {
        const char* raw = HLunaServiceMessage(msg);
        if (!raw) return true;
        const auto parsed = nlohmann::json::parse(raw, nullptr, false);
        if (!parsed.is_object() || !parsed.contains("settings") || !parsed["settings"].is_object())
            return true;
        const auto& settings = parsed["settings"];
        if (!settings.contains("soundOutputDigital")) return true;
        const std::string mode = settings.value("soundOutputDigital", std::string());
        {
            std::lock_guard<std::mutex> lock(capState().mu);
            capState().snap.soundOutputDigital = mode;
            capState().snap.digitalPassThrough = (mode == "passThrough");
        }
        std::fprintf(stderr, "silo-earc: soundOutputDigital=%s\n", mode.c_str());
        return true;
    };
    if (HLunaServiceCall(
            "luna://com.webos.settingsservice/getSystemSettings",
            R"({"category":"sound","keys":["soundOutputDigital"],"subscribe":true})",
            &st.soundCtx) != 0) {
        std::fprintf(stderr, "silo-earc: getSystemSettings subscribe failed\n");
    }
#endif
}

EarcCapabilitySnapshot earcCapabilitySnapshot() {
#ifdef TARGET_WEBOS
    std::lock_guard<std::mutex> lock(capState().mu);
    return capState().snap;
#else
    return {};
#endif
}

bool earcTrueHdAvailable() {
    {
        std::lock_guard<std::mutex> lock(gOverrideMu);
        if (gTestOverride.has_value()) return *gTestOverride;
    }
#ifdef TARGET_WEBOS
    const EarcCapabilitySnapshot s = earcCapabilitySnapshot();
    return s.hwOk && s.eARCActive && s.digitalPassThrough && s.supportsTrueHD;
#else
    return false;
#endif
}

std::string earcTrueHdUnavailableReason() {
    if (earcTrueHdAvailable()) return {};
#ifdef TARGET_WEBOS
    const EarcCapabilitySnapshot s = earcCapabilitySnapshot();
    if (!s.probed) return "eARC capability not initialized";
    if (!s.hwOk) {
        return "webOS eARC bypass unavailable (ctl=" + std::to_string(int(s.ctlOk)) +
               " ipc=" + std::to_string(int(s.ipcOk)) +
               " gst=" + std::to_string(int(s.gstSinkOk)) + ")";
    }
    if (!s.eARCActive) return "eARC not active (output=" + s.arcActivation + ")";
    if (!s.digitalPassThrough)
        return "Digital Sound Output is " +
               (s.soundOutputDigital.empty() ? std::string("not Pass Through")
                                             : s.soundOutputDigital);
    if (!s.supportsTrueHD) return "eARC receiver did not advertise TrueHD";
#endif
    return "no Starfish codec for audio codec: truehd";
}

struct EarcAudioBypass::Impl {
    bool immersiveAtmos = false;
    TrueHdMatPacker packer;
    mutable std::mutex mu;
    EarcBypassStats stats;
    std::atomic<std::uint64_t> probeBuffersAtomic{0};
    std::atomic<unsigned int> converterUidAtomic{0};
    std::atomic<bool> umiRegisteredAtomic{false};
    std::atomic<bool> isMixedAtomic{true};

#ifdef TARGET_WEBOS
    int controlFd = -1;
    int ipcFd = -1;
    GstElement* pipeline = nullptr;
    GstElement* source = nullptr;
    GstElement* sink = nullptr;
    GstElement* starfish = nullptr;
    GstPad* videoPad = nullptr;
    std::string umiPipeline;
    unsigned int rate = 0;
    unsigned int channels = 0;
    std::uint64_t staleBaseTime = UINT64_MAX;
    std::uint32_t staleSegment = 0;
    bool playing = true;
    bool videoStarted = false;
    std::set<unsigned int> preexistingConverters;
    unsigned int probeBuffers = 0;

    explicit Impl(bool atmos)
        : immersiveAtmos(atmos),
          controlFd(open(kControlDevice, O_RDWR | O_CLOEXEC)),
          ipcFd(open(kIpcDevice, O_RDWR | O_CLOEXEC)) {
        stats.state = "waiting-attach";
    }

    ~Impl() {
        destroyPipelineLocked();
        if (videoPad) {
            gst_object_unref(videoPad);
            videoPad = nullptr;
        }
        if (starfish) {
            gst_object_unref(starfish);
            starfish = nullptr;
        }
        if (controlFd >= 0) close(controlFd);
        if (ipcFd >= 0) close(ipcFd);
    }

    bool isMixedLocked() const {
        const auto earc = outputTypeIoctl(controlFd, SNDRV_CTL_IOCTL_ELEM_READ);
        return !earc || (*earc)[4] == kEarcMixAll;
    }

    void mixOutputLocked() {
        if (const auto earc = outputTypeIoctl(controlFd, SNDRV_CTL_IOCTL_ELEM_READ)) {
            outputTypeIoctl(controlFd, SNDRV_CTL_IOCTL_ELEM_WRITE,
                            {(*earc)[0], kEarcCodecPcm, 0, 0, kEarcMixAll});
        }
    }

    void reportQualityLocked(const std::string& pipelineInfo, const std::string& categoryInfo) {
        const std::string payload =
            "{\"categoryType\":\"audioInputInfo\",\"requestType\":\"setAudioInputInfo\","
            "\"pipelineInfo\":{" +
            umiPipeline + pipelineInfo + "},\"categoryInfo\":{" + categoryInfo + "}}";
        callAudioLuna("tv/setQualityAttribute", payload);
    }

    bool createPipelineLocked(unsigned int outRate, unsigned int outChannels) {
        destroyPipelineLocked();

        const std::string format =
            "S16LE,acmod=(uint)0,es=(boolean)true,codec-str=(string)mat,"
            "clock-x4=(boolean)" +
            std::string(outRate == 192000u ? "true" : "false") +
            ",data-rate=(int)" + std::to_string(outRate) +
            ",data-channels=(int)" + std::to_string(outChannels) + ",data-bps=(int)16";
        const std::string desc =
            "appsrc name=source format=time max-bytes=" + std::to_string(outRate * outChannels) +
            " caps=\"audio/x-raw,format=" + format +
            ",layout=interleaved,rate=" + std::to_string(outRate) +
            ",channels=" + std::to_string(outChannels) +
            ",channel-mask=(bitmask)0xc3f\" ! audiosink name=sink mixer=true index=" +
            std::to_string(kMixerPort) + " lipsync=true pcm-multi-ch=true";

        GError* err = nullptr;
        pipeline = gst_parse_launch(desc.c_str(), &err);
        if (!pipeline) {
            stats.state = "error";
            stats.reason = err && err->message ? err->message : "gst_parse_launch failed";
            std::fprintf(stderr, "silo-earc: pipeline creation failed: %s\n", stats.reason.c_str());
            if (err) g_error_free(err);
            return false;
        }
        if (err) g_error_free(err);

        source = gst_bin_get_by_name(GST_BIN(pipeline), "source");
        sink = gst_bin_get_by_name(GST_BIN(pipeline), "sink");
        if (source) gst_object_unref(source);
        if (sink) gst_object_unref(sink);
        if (!source || !sink) {
            stats.state = "error";
            stats.reason = "appsrc/audiosink missing in pipeline";
            destroyPipelineLocked();
            return false;
        }

        mixOutputLocked();
        preexistingConverters = listAudioConverters();

        GstPad* pad = gst_element_get_static_pad(sink, "sink");
        if (pad) {
            gst_pad_add_probe(
                pad, GST_PAD_PROBE_TYPE_BUFFER,
                [](GstPad*, GstPadProbeInfo* info, gpointer self) -> GstPadProbeReturn {
                    static_cast<Impl*>(self)->onSinkBuffer(info);
                    return GST_PAD_PROBE_OK;
                },
                this, nullptr);
            gst_object_unref(pad);
        }

        rate = outRate;
        channels = outChannels;
        probeBuffers = 0;
        stats.rate = rate;
        stats.channels = channels;
        stats.state = "waiting-passthrough";
        stats.reason.clear();
        gst_element_set_state(pipeline, GST_STATE_PAUSED);
        std::fprintf(stderr, "silo-earc: created MAT pipeline rate=%u ch=%u atmos=%d\n",
                     rate, channels, int(immersiveAtmos));
        return true;
    }

    void destroyPipelineLocked() {
        if (!pipeline) return;
        gst_element_set_state(pipeline, GST_STATE_NULL);
        gst_object_unref(pipeline);
        pipeline = nullptr;
        source = nullptr;
        sink = nullptr;
        rate = 0;
        channels = 0;
        if (probeBuffers > 0) {
            callAudioLuna("UMI/disconnect", "{" + umiPipeline + "," + umiMixerFragment() + "}");
            callAudioLuna("UMI/unregister", "{" + umiPipeline + "," + kUmiAttributeFragment + "}");
        }
        mixOutputLocked();
        stats.umiRegistered = false;
        stats.isMixed = true;
        stats.state = "off";
    }

    void onSinkBuffer(GstPadProbeInfo* info) {
        // Called on GStreamer streaming thread; do not lock mu_ around Luna calls.
        const unsigned int index = probeBuffers++;
        if (index == 0) {
            g_object_set(sink, "pcm-multi-ch", FALSE, nullptr);
            unsigned int converter = 0;
            for (const unsigned int uid : listAudioConverters()) {
                if (preexistingConverters.find(uid) == preexistingConverters.end()) {
                    converter = uid;
                }
            }
            if (converter != 0) {
                configureAudioConverter(ipcFd, converter, rate, channels, 16);
                std::fprintf(stderr, "silo-earc: configured srcbin converter %08x rate=%u ch=%u\n",
                             converter, rate, channels);
            } else {
                std::fprintf(stderr, "silo-earc: warning: no new srcbin converter found\n");
            }
            callAudioLuna("UMI/register", "{" + umiPipeline + "}");
            reportQualityLocked(
                ",\"resource\":\"AMIXER" + std::to_string(kMixerPort) +
                    "\",\"sourceType\":\"MEDIA\",\"sourceAttribute\":\"MEDIA\","
                    "\"contentType\":\"movie\",\"pipelinetype\":\"audiovideo\"",
                "\"codec\":\"truehd\",\"channel\":\"" + std::to_string(channels) +
                    "\",\"immersive\":\"" + std::string(immersiveAtmos ? "atmos" : "none") + "\"");
            callAudioLuna("UMI/connect",
                          "{" + umiPipeline + "," + umiMixerFragment() + "," +
                              kUmiAttributeFragment + ",\"activate\":true}");
            converterUidAtomic.store(converter, std::memory_order_relaxed);
            umiRegisteredAtomic.store(true, std::memory_order_relaxed);
        } else if (index == 1) {
            g_object_set(sink, "pcm-multi-ch", TRUE, nullptr);
        }

        probeBuffersAtomic.store(probeBuffers, std::memory_order_relaxed);
        const bool mixed = isMixedLocked();
        isMixedAtomic.store(mixed, std::memory_order_relaxed);
        if (index == 0 || !mixed) return;

        // Mute bitstream payload while eARC output is still in mixed PCM mode.
        GstBuffer* buf = gst_buffer_make_writable(GST_PAD_PROBE_INFO_BUFFER(info));
        GST_PAD_PROBE_INFO_DATA(info) = buf;
        gst_buffer_memset(buf, 0, 0, gst_buffer_get_size(buf));
    }

    void syncLocked() {
        if (!pipeline || !starfish || !playing || GST_STATE(starfish) != GST_STATE_PLAYING)
            return;

        const GstClockTime baseTime = gst_element_get_base_time(starfish);
        if (baseTime == staleBaseTime ||
            (GST_STATE_TARGET(pipeline) == GST_STATE_PLAYING &&
             baseTime == gst_element_get_base_time(pipeline))) {
            return;
        }

        const bool mixed = isMixedLocked();
        isMixedAtomic.store(mixed, std::memory_order_relaxed);
        if (mixed) return;

        GstClock* clock = gst_element_get_clock(starfish);
        if (!clock) return;

        gst_element_set_state(pipeline, GST_STATE_PAUSED);
        gst_pipeline_use_clock(GST_PIPELINE(pipeline), clock);
        gst_object_unref(clock);
        gst_element_set_start_time(pipeline, GST_CLOCK_TIME_NONE);
        gst_element_set_base_time(pipeline, baseTime);
        gst_element_set_state(pipeline, GST_STATE_PLAYING);
        stats.state = "active";
        std::fprintf(stderr, "silo-earc: synced to Starfish clock baseTime=%llu\n",
                     static_cast<unsigned long long>(baseTime));
    }
#else
    explicit Impl(bool atmos) : immersiveAtmos(atmos) {}
#endif
};

EarcAudioBypass::EarcAudioBypass(bool immersiveAtmos)
    : impl_(std::make_unique<Impl>(immersiveAtmos)) {}

EarcAudioBypass::~EarcAudioBypass() {
    shutdown();
}

#ifdef TARGET_WEBOS
void EarcAudioBypass::attach(GstElement* starfishPipeline, GstElement* videoSink,
                             const char* mediaId) {
    if (!impl_ || !starfishPipeline || !videoSink || !mediaId || !*mediaId) return;
    std::lock_guard<std::mutex> lock(impl_->mu);
    if (impl_->videoPad) gst_object_unref(impl_->videoPad);
    if (impl_->starfish) gst_object_unref(impl_->starfish);
    impl_->umiPipeline =
        "\"pipelineId\":\"" + std::string(mediaId) + "\",\"streamType\":\"umimedia\"";
    impl_->starfish = GST_ELEMENT(gst_object_ref(starfishPipeline));
    impl_->videoPad = gst_element_get_static_pad(videoSink, "sink");
    impl_->stats.state = impl_->videoPad ? "waiting-segment" : "error";
    if (!impl_->videoPad) impl_->stats.reason = "videoSink has no sink pad";
    std::fprintf(stderr, "silo-earc: attached mediaId=%s videoPad=%p\n", mediaId,
                 static_cast<void*>(impl_->videoPad));
}
#endif

bool EarcAudioBypass::isAttached() const {
    if (!impl_) return false;
#ifdef TARGET_WEBOS
    std::lock_guard<std::mutex> lock(impl_->mu);
    return impl_->starfish != nullptr && impl_->videoPad != nullptr;
#else
    return false;
#endif
}

void EarcAudioBypass::setPlaying(bool playing) {
    if (!impl_) return;
#ifdef TARGET_WEBOS
    std::lock_guard<std::mutex> lock(impl_->mu);
    impl_->playing = playing;
    if (!playing && impl_->pipeline) {
        gst_element_set_state(impl_->pipeline, GST_STATE_PAUSED);
    } else if (playing) {
        impl_->syncLocked();
    }
#else
    (void)playing;
#endif
}

void EarcAudioBypass::onVideoStarted() {
    if (!impl_) return;
#ifdef TARGET_WEBOS
    std::lock_guard<std::mutex> lock(impl_->mu);
    impl_->syncLocked();
    if (impl_->pipeline && !impl_->videoStarted) {
        impl_->videoStarted = true;
        impl_->reportQualityLocked("", "");
        impl_->stats.videoStartedReported = true;
        std::fprintf(stderr, "silo-earc: triggered post-first-frame A/V sync recalibration\n");
    }
#endif
}

void EarcAudioBypass::sync() {
    if (!impl_) return;
#ifdef TARGET_WEBOS
    std::lock_guard<std::mutex> lock(impl_->mu);
    impl_->syncLocked();
#endif
}

void EarcAudioBypass::flush() {
    if (!impl_) return;
    std::lock_guard<std::mutex> lock(impl_->mu);
    impl_->packer.reset();
#ifdef TARGET_WEBOS
    if (impl_->pipeline && impl_->source) {
        gst_element_set_state(impl_->pipeline, GST_STATE_PAUSED);
        gst_element_send_event(impl_->source, gst_event_new_flush_start());
        gst_element_send_event(impl_->source, gst_event_new_flush_stop(FALSE));
    }
    if (impl_->starfish) {
        impl_->staleBaseTime = gst_element_get_base_time(impl_->starfish);
    }
    if (GstEvent* ev = impl_->videoPad
                           ? gst_pad_get_sticky_event(impl_->videoPad, GST_EVENT_SEGMENT, 0)
                           : nullptr) {
        impl_->staleSegment = gst_event_get_seqnum(ev);
        gst_event_unref(ev);
    }
    impl_->videoStarted = false;
#endif
}

FeedResult EarcAudioBypass::addPacket(const Packet& packet) {
    if (!impl_) return FeedResult::Error;
#ifdef TARGET_WEBOS
    std::lock_guard<std::mutex> lock(impl_->mu);
    GstEvent* ev = impl_->videoPad
                       ? gst_pad_get_sticky_event(impl_->videoPad, GST_EVENT_SEGMENT, 0)
                       : nullptr;
    if (!ev) return FeedResult::BufferFull;

    const guint32 seqnum = gst_event_get_seqnum(ev);
    GstSegment segment;
    gst_event_copy_segment(ev, &segment);
    gst_event_unref(ev);

    if (seqnum == impl_->staleSegment) return FeedResult::BufferFull;

    if (impl_->source) {
        guint64 level = 0;
        g_object_get(impl_->source, "current-level-bytes", &level, nullptr);
        if (level >= static_cast<guint64>(impl_->rate) * impl_->channels) {
            impl_->syncLocked();
            return FeedResult::BufferFull;
        }
    }

    const std::uint8_t* raw =
        packet.data ? reinterpret_cast<const std::uint8_t*>(packet.data->data()) : nullptr;
    if (!raw || packet.size() == 0) return FeedResult::Ok;

    impl_->packer.pushAccessUnit(raw, packet.size(), packet.feedPtsNs());
    while (impl_->packer.hasOutput()) {
        const auto& out = impl_->packer.frontOutput();
        if (!impl_->pipeline || out.outputRate != impl_->rate ||
            TrueHdMatPacker::kOutputChannels != impl_->channels) {
            if (!impl_->createPipelineLocked(out.outputRate, TrueHdMatPacker::kOutputChannels)) {
                impl_->packer.popOutput();
                return FeedResult::Error;
            }
        }
        const guint64 runningTime =
            out.ptsNs < 0
                ? GST_CLOCK_TIME_NONE
                : gst_segment_to_running_time(&segment, GST_FORMAT_TIME,
                                              static_cast<guint64>(out.ptsNs));
        if (runningTime != GST_CLOCK_TIME_NONE && impl_->source) {
            GstBuffer* buffer = gst_buffer_new_allocate(nullptr, out.bytes.size(), nullptr);
            if (buffer) {
                GstMapInfo map;
                if (gst_buffer_map(buffer, &map, GST_MAP_WRITE)) {
                    std::memcpy(map.data, out.bytes.data(), out.bytes.size());
                    gst_buffer_unmap(buffer, &map);
                }
                GST_BUFFER_PTS(buffer) = runningTime;
                GstFlowReturn ret = GST_FLOW_OK;
                g_signal_emit_by_name(impl_->source, "push-buffer", buffer, &ret);
                gst_buffer_unref(buffer);
                ++impl_->stats.buffersPushed;
            }
        }
        impl_->packer.popOutput();
    }

    impl_->syncLocked();
    return FeedResult::Ok;
#else
    (void)packet;
    return FeedResult::Error;
#endif
}

void EarcAudioBypass::shutdown() {
    if (!impl_) return;
#ifdef TARGET_WEBOS
    std::lock_guard<std::mutex> lock(impl_->mu);
    impl_->destroyPipelineLocked();
#endif
}

EarcBypassStats EarcAudioBypass::stats() const {
    if (!impl_) return {};
    std::lock_guard<std::mutex> lock(impl_->mu);
    EarcBypassStats out = impl_->stats;
    out.probeBuffers = impl_->probeBuffersAtomic.load(std::memory_order_relaxed);
    out.converterUid = impl_->converterUidAtomic.load(std::memory_order_relaxed);
    out.umiRegistered = impl_->umiRegisteredAtomic.load(std::memory_order_relaxed);
    out.isMixed = impl_->isMixedAtomic.load(std::memory_order_relaxed);
    return out;
}

} // namespace player
