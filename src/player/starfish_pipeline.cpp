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
#include "player/dv_fel_session.hpp"
#include "player/earc_audio_webos.hpp"
#include "platform/crash_handler.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>

#include <dlfcn.h>

#include <gst/gst.h>
#include <starfish-media-pipeline/StarfishMediaAPIs.h>
#include <player-factory/custompipeline.hpp>
#include <player-factory/customplayer.hpp>

namespace player {
namespace {

// Read-only hardware/GStreamer topology probe for DV P7 FEL investigation on webOS.
// Mirrors webosbrew/webos-userland PipelineGStreamerElements layout without mutating
// any GStreamer element or pad.
struct StarfishGstElements {
    void* pipeline;
    void* videoSrc;
    uint32_t videoBufferSettings[4];
    void* audioSrc;
    uint32_t audioBufferSettings[4];
    void* videoQueue;
    void* videoDecoder;
    void* videoParse;
    void* videoSink;
};

int probeVdecFirmwareIsNew() {
    static const char* const kPaths[] = {"/lib/firmware/vdec.bin", "/usr/lib/firmware/vdec.bin"};
    for (const char* path : kPaths) {
        FILE* f = std::fopen(path, "rb");
        if (!f) continue;
        std::string buf(65536, '\0');
        std::string tail;
        bool found = false;
        while (true) {
            const size_t n = std::fread(buf.data(), 1, buf.size(), f);
            if (n == 0) break;
            std::string chunk = tail;
            chunk.append(buf.data(), n);
            if (chunk.find("vx_codec") != std::string::npos) {
                found = true;
                break;
            }
            tail = chunk.size() >= 8 ? chunk.substr(chunk.size() - 8) : chunk;
        }
        std::fclose(f);
        return found ? 1 : 0;
    }
    return -1;
}

std::string readGstStringProp(GstElement* elem, const GParamSpec* spec) {
    if (!elem || !spec || G_PARAM_SPEC_VALUE_TYPE(spec) != G_TYPE_STRING ||
        !(spec->flags & G_PARAM_READABLE)) {
        return "-";
    }
    GValue v = G_VALUE_INIT;
    g_value_init(&v, G_TYPE_STRING);
    g_object_get_property(G_OBJECT(elem), spec->name, &v);
    const gchar* s = g_value_get_string(&v);
    std::string out = s ? s : "<null>";
    g_value_unset(&v);
    return out;
}

GstElement* findStarfishGstPipeline(mediapipeline::CustomPipeline* cp, int& matchOffset,
                                    int& patternIdx, GstElement** videoSinkOut = nullptr) {
    matchOffset = -1;
    patternIdx = -1;
    if (videoSinkOut) *videoSinkOut = nullptr;
    if (!cp) return nullptr;
    const auto* mem = reinterpret_cast<const uint8_t*>(cp);
    // Patterns match Silo's bufferingCtrInfo ({qBuf=0, srcMin=1MB, srcMax=8MB, maxBuf=0})
    // and Kodi's ({0, 0, 8MB, 0}).
    static constexpr std::array<uint32_t, 4> kPatterns[] = {
        {0u, 1u * 1024u * 1024u, 8u * 1024u * 1024u, 0u},
        {0u, 0u, 8u * 1024u * 1024u, 0u},
    };
    const size_t baseOff = offsetof(StarfishGstElements, videoBufferSettings);
    for (int p = 0; p < 2; ++p) {
        for (int off = static_cast<int>(baseOff); off < 2048; off += 4) {
            if (std::memcmp(mem + off, kPatterns[p].data(), sizeof(uint32_t) * 4) != 0) continue;
            const auto* elems = reinterpret_cast<const StarfishGstElements*>(mem + off - baseOff);
            if (!elems->pipeline) continue;
            // Basic sanity: aligned non-null heap pointer and valid GstBin.
            const auto addr = reinterpret_cast<uintptr_t>(elems->pipeline);
            if (addr < 0x10000u || (addr & (sizeof(void*) - 1)) != 0) continue;
            if (GST_IS_BIN(elems->pipeline)) {
                matchOffset = off;
                patternIdx = p;
                GstElement* bin = static_cast<GstElement*>(elems->pipeline);
                if (videoSinkOut) {
                    const auto vsAddr = reinterpret_cast<uintptr_t>(elems->videoSink);
                    if (elems->videoSink && vsAddr >= 0x10000u &&
                        (vsAddr & (sizeof(void*) - 1)) == 0 && GST_IS_ELEMENT(elems->videoSink)) {
                        *videoSinkOut = static_cast<GstElement*>(elems->videoSink);
                    } else {
                        // Fallback: walk bin for the video sink element.
                        GstIterator* it = gst_bin_iterate_recurse(GST_BIN(bin));
                        GValue item = G_VALUE_INIT;
                        while (it && gst_iterator_next(it, &item) == GST_ITERATOR_OK) {
                            auto* e = static_cast<GstElement*>(g_value_get_object(&item));
                            if (e) {
                                const char* tn = G_OBJECT_TYPE_NAME(e);
                                const std::string s = tn ? tn : "";
                                if (s.find("VideoSink") != std::string::npos ||
                                    s.find("vsink") != std::string::npos ||
                                    s.find("video_sink") != std::string::npos) {
                                    *videoSinkOut = e;
                                    g_value_unset(&item);
                                    break;
                                }
                            }
                            g_value_unset(&item);
                        }
                        if (it) gst_iterator_free(it);
                    }
                }
                return bin;
            }
        }
    }
    return nullptr;
}

std::string probeGStreamerTopology(StarfishMediaAPIs* api, const char* stage) {
    guint maj = 0, min = 0, mic = 0, nano = 0;
    gst_version(&maj, &min, &mic, &nano);
    const int vdecNew = probeVdecFirmwareIsNew();
    std::string out = std::string(stage) + " gst=" + std::to_string(maj) + "." +
                      std::to_string(min) + "." + std::to_string(mic) + "." +
                      std::to_string(nano) + " vdecNew=" + std::to_string(vdecNew);
    if (!api || !api->player) return out + " pipe=null_player";
    try {
        auto* player = static_cast<mediapipeline::CustomPlayer*>(api->player.get());
        auto pipelinePtr = player->getPipeline();
        if (!pipelinePtr) return out + " pipe=null_pipeline";
        auto* cp = static_cast<mediapipeline::CustomPipeline*>(pipelinePtr.get());
        int off = -1, pat = -1;
        GstElement* bin = findStarfishGstPipeline(cp, off, pat);
        if (!bin) return out + " pipe=not_found";
        out += " pipe=ok(off=" + std::to_string(off) + ",pat=" + std::to_string(pat) + ")";
        GstIterator* it = gst_bin_iterate_recurse(GST_BIN(bin));
        if (!it) return out + " iter=null";
        GstElement* parser = nullptr;
        GstElement* dvBin = nullptr;
        GValue item = G_VALUE_INIT;
        std::string names;
        std::string shvcInfo;
        unsigned count = 0;
        unsigned retries = 0;
        while (count < 96) {
            const GstIteratorResult r = gst_iterator_next(it, &item);
            if (r == GST_ITERATOR_RESYNC && ++retries <= 2) {
                gst_iterator_resync(it);
                continue;
            }
            if (r != GST_ITERATOR_OK) break;
            auto* e = static_cast<GstElement*>(g_value_get_object(&item));
            if (e) {
                const char* tname = G_OBJECT_TYPE_NAME(e);
                const std::string t = tname ? tname : "?";
                if (!names.empty()) names += ",";
                names += t;
                if (!parser && t == "GstH265Parse") parser = GST_ELEMENT(gst_object_ref(e));
                if (!dvBin && t == "GstDVBin") dvBin = GST_ELEMENT(gst_object_ref(e));
                auto* klass = G_OBJECT_GET_CLASS(e);
                auto* sh = g_object_class_find_property(klass, "shvc-layer");
                auto* dv = g_object_class_find_property(klass, "dolby-vision-layer");
                if (sh || dv) {
                    GstState cur = GST_STATE_NULL, pend = GST_STATE_VOID_PENDING;
                    gst_element_get_state(e, &cur, &pend, 0);
                    if (!shvcInfo.empty()) shvcInfo += ";";
                    shvcInfo += t + "(st=" + std::to_string(int(cur)) +
                                ",shvc=" + readGstStringProp(e, sh) +
                                ",w=" + std::string((sh && (sh->flags & G_PARAM_WRITABLE)) ? "1" : "0") +
                                ",dv=" + readGstStringProp(e, dv) + ")";
                }
            }
            ++count;
            g_value_reset(&item);
        }
        if (G_VALUE_TYPE(&item)) g_value_unset(&item);
        gst_iterator_free(it);
        bool h265DirectDvBin = false;
        if (parser && dvBin) {
            GstPad* src = gst_element_get_static_pad(parser, "src");
            GstPad* peer = src ? gst_pad_get_peer(src) : nullptr;
            GstElement* next = peer ? gst_pad_get_parent_element(peer) : nullptr;
            h265DirectDvBin = (next == dvBin);
            if (next) gst_object_unref(next);
            if (peer) gst_object_unref(peer);
            if (src) gst_object_unref(src);
        }
        if (parser) gst_object_unref(parser);
        if (dvBin) gst_object_unref(dvBin);
        out += " directH265ToDVBin=" + std::string(h265DirectDvBin ? "1" : "0");
        out += " shvc=[" + shvcInfo + "]";
        out += " elems=[" + names + "]";
    } catch (...) {
        out += " pipe=exception";
    }
    return out;
}

bool dvFelEnvEnabled() {
    const char* raw = std::getenv("SILO_DV_P7_FEL");
    if (!raw || !*raw) return true; // default ON on webOS (fail-closed to P7 raw)
    return std::strcmp(raw, "0") != 0 && std::strcmp(raw, "false") != 0 &&
           std::strcmp(raw, "FALSE") != 0 && std::strcmp(raw, "off") != 0 &&
           std::strcmp(raw, "OFF") != 0;
}

bool detectWebOs26Decoder() {
    const int isNew = probeVdecFirmwareIsNew();
    if (isNew >= 0) return isNew == 1;
    guint maj = 0, min = 0, mic = 0, nano = 0;
    gst_version(&maj, &min, &mic, &nano);
    return maj > 1 || min > 24 || (min == 24 && mic > 0);
}

// Stateless deep-element-added callback: configures GstLXVideoDec for 2-layer
// SHVC mode before it enters PLAYING (matches Kodi FelProbe.inc & gstdovifel.c).
void onFelDeepElementAdded(GstBin*, GstBin*, GstElement* e, gpointer) {
    if (!e) return;
    const char* name = G_OBJECT_TYPE_NAME(e);
    if (!name || std::strcmp(name, "GstLXVideoDec") != 0) return;
    auto* sh = g_object_class_find_property(G_OBJECT_GET_CLASS(e), "shvc-layer");
    const GstState st = GST_STATE(e);
    if (st <= GST_STATE_READY && sh && (sh->flags & G_PARAM_WRITABLE) &&
        G_PARAM_SPEC_VALUE_TYPE(sh) == G_TYPE_STRING && readGstStringProp(e, sh) != "el") {
        g_object_set(G_OBJECT(e), "shvc-layer", "el", nullptr);
    }
    std::fprintf(stderr, "silo-player: fel deep-added GstLXVideoDec st=%d shvc=%s\n",
                 int(st), readGstStringProp(e, sh).c_str());
}

// Bypasses GstH265Parse's chain function (which cannot split 2-layer SHVC AUs)
// by forwarding buffers and normalized P8 byte-stream/AU caps straight from
// h265parse's sink pad to its src pad (into GstDVBin). Owned by GStreamer via
// the pad probe's GDestroyNotify so teardown is automatic and leak-free.
struct FelH265Relay {
    GstPad* src = nullptr;
    std::atomic<bool> primed{false};

    explicit FelH265Relay(GstPad* s) : src(s) {}
    ~FelH265Relay() {
        if (src) gst_object_unref(src);
    }

    bool forwardEvent(GstEvent* event) {
        const GstEventType type = GST_EVENT_TYPE(event);
        if (type == GST_EVENT_CAPS) {
            GstCaps* caps = nullptr;
            gst_event_parse_caps(event, &caps);
            if (!caps || !gst_caps_is_fixed(caps) ||
                !gst_structure_has_name(gst_caps_get_structure(caps, 0), "video/x-h265")) {
                gst_event_unref(event);
                return false;
            }
            GstCaps* copy = gst_caps_copy(caps);
            GstStructure* str = gst_caps_get_structure(copy, 0);
            gst_structure_remove_field(str, "codec_data");
            gst_structure_set(str,
                              "stream-format", G_TYPE_STRING, "byte-stream",
                              "alignment", G_TYPE_STRING, "au",
                              "parsed", G_TYPE_BOOLEAN, TRUE,
                              "width", G_TYPE_INT, 3840,
                              "height", G_TYPE_INT, 2160,
                              "dolby-vision", G_TYPE_BOOLEAN, TRUE,
                              "dolby-vision-profile", G_TYPE_INT, 8,
                              nullptr);
            GstEvent* out = gst_event_new_caps(copy);
            gst_event_set_seqnum(out, gst_event_get_seqnum(event));
            gst_caps_unref(copy);
            gst_event_unref(event);
            event = out;
        }
        return gst_pad_push_event(src, event) != FALSE;
    }

    bool prime(GstPad* sink) {
        if (primed.load(std::memory_order_acquire)) return true;
        for (GstEventType type : {GST_EVENT_STREAM_START, GST_EVENT_CAPS, GST_EVENT_SEGMENT}) {
            GstEvent* existing = gst_pad_get_sticky_event(src, type, 0);
            GstEvent* original = gst_pad_get_sticky_event(sink, type, 0);
            const bool available = (existing != nullptr) || (original != nullptr);
            if (type == GST_EVENT_CAPS && available) {
                GstEvent* capsEv = original ? original : gst_event_ref(existing);
                original = nullptr;
                if (!forwardEvent(capsEv)) {
                    if (existing) gst_event_unref(existing);
                    return false;
                }
            } else if (!existing && original) {
                GstEvent* ev = original;
                original = nullptr;
                if (!forwardEvent(ev)) return false;
            }
            if (original) gst_event_unref(original);
            if (existing) gst_event_unref(existing);
            if (!available) return false;
        }
        primed.store(true, std::memory_order_release);
        return true;
    }

    static GstPadProbeReturn onProbe(GstPad* pad, GstPadProbeInfo* info, gpointer data) {
        auto& self = *static_cast<FelH265Relay*>(data);
        const GstPadProbeType type = GST_PAD_PROBE_INFO_TYPE(info);
        if (type & (GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM | GST_PAD_PROBE_TYPE_EVENT_FLUSH)) {
            GstEvent* ev = GST_PAD_PROBE_INFO_EVENT(info);
            if (!ev) return GST_PAD_PROBE_OK;
            const GstEventType evType = GST_EVENT_TYPE(ev);
            if (evType == GST_EVENT_STREAM_START || evType == GST_EVENT_FLUSH_STOP) {
                self.primed.store(false, std::memory_order_release);
            }
            if (GST_EVENT_IS_STICKY(ev)) gst_pad_store_sticky_event(pad, ev);
            self.forwardEvent(gst_event_ref(ev));
            return GST_PAD_PROBE_DROP;
        }
        if (type & GST_PAD_PROBE_TYPE_BUFFER_LIST) {
            GstBufferList* list = GST_PAD_PROBE_INFO_BUFFER_LIST(info);
            if (!list) return GST_PAD_PROBE_OK;
            GstFlowReturn flow = GST_FLOW_NOT_NEGOTIATED;
            if (self.prime(pad)) flow = gst_pad_push_list(self.src, gst_buffer_list_ref(list));
            gst_buffer_list_unref(list);
            GST_PAD_PROBE_INFO_DATA(info) = nullptr;
            GST_PAD_PROBE_INFO_FLOW_RETURN(info) = flow;
            return GST_PAD_PROBE_HANDLED;
        }
        if (!(type & GST_PAD_PROBE_TYPE_BUFFER)) return GST_PAD_PROBE_OK;
        GstBuffer* buf = GST_PAD_PROBE_INFO_BUFFER(info);
        if (!buf) return GST_PAD_PROBE_OK;
        GstFlowReturn flow = GST_FLOW_NOT_NEGOTIATED;
        if (self.prime(pad)) flow = gst_pad_push(self.src, gst_buffer_ref(buf));
        gst_buffer_unref(buf);
        GST_PAD_PROBE_INFO_DATA(info) = nullptr;
        GST_PAD_PROBE_INFO_FLOW_RETURN(info) = flow;
        return GST_PAD_PROBE_HANDLED;
    }

    static bool install(GstElement* parser, GstElement* dvBin, gulong& probeId, GstPad*& sinkPad) {
        sinkPad = gst_element_get_static_pad(parser, "sink");
        GstPad* srcPad = gst_element_get_static_pad(parser, "src");
        GstPad* peer = srcPad ? gst_pad_get_peer(srcPad) : nullptr;
        GstElement* next = peer ? gst_pad_get_parent_element(peer) : nullptr;
        const bool direct = (next == dvBin);
        if (next) gst_object_unref(next);
        if (peer) gst_object_unref(peer);
        if (!sinkPad || !srcPad || !direct || !gst_pad_is_linked(sinkPad)) {
            if (srcPad) gst_object_unref(srcPad);
            if (sinkPad) gst_object_unref(sinkPad);
            sinkPad = nullptr;
            return false;
        }
        auto* relay = new FelH265Relay(srcPad);
        probeId = gst_pad_add_probe(
            sinkPad,
            static_cast<GstPadProbeType>(GST_PAD_PROBE_TYPE_BUFFER |
                                         GST_PAD_PROBE_TYPE_BUFFER_LIST |
                                         GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM |
                                         GST_PAD_PROBE_TYPE_EVENT_FLUSH),
            onProbe, relay, [](gpointer p) { delete static_cast<FelH265Relay*>(p); });
        if (!probeId) {
            gst_object_unref(sinkPad);
            sinkPad = nullptr;
            return false;
        }
        return true;
    }
};

bool armStarfishFelPipeline(StarfishMediaAPIs* api) {
    if (!api || !api->player) return false;
    try {
        auto* player = static_cast<mediapipeline::CustomPlayer*>(api->player.get());
        auto pipelinePtr = player->getPipeline();
        if (!pipelinePtr) return false;
        auto* cp = static_cast<mediapipeline::CustomPipeline*>(pipelinePtr.get());
        int off = -1, pat = -1;
        GstElement* pipeline = findStarfishGstPipeline(cp, off, pat);
        if (!pipeline || !GST_IS_BIN(pipeline)) return false;

        GstIterator* it = gst_bin_iterate_recurse(GST_BIN(pipeline));
        if (!it) return false;
        GstElement* parser = nullptr;
        GstElement* dvBin = nullptr;
        GValue item = G_VALUE_INIT;
        unsigned count = 0, shvcFound = 0, retries = 0;
        GstIteratorResult res = GST_ITERATOR_ERROR;
        while (count < 96) {
            res = gst_iterator_next(it, &item);
            if (res == GST_ITERATOR_RESYNC && ++retries <= 2) {
                gst_iterator_resync(it);
                continue;
            }
            if (res != GST_ITERATOR_OK) break;
            auto* e = static_cast<GstElement*>(g_value_get_object(&item));
            if (e) {
                const char* tn = G_OBJECT_TYPE_NAME(e);
                if (tn && !parser && std::strcmp(tn, "GstH265Parse") == 0) {
                    parser = GST_ELEMENT(gst_object_ref(e));
                }
                if (g_object_class_find_property(G_OBJECT_GET_CLASS(e), "shvc-layer")) {
                    ++shvcFound;
                    if (tn && !dvBin && std::strcmp(tn, "GstDVBin") == 0) {
                        dvBin = GST_ELEMENT(gst_object_ref(e));
                    }
                }
            }
            ++count;
            g_value_reset(&item);
        }
        if (G_VALUE_TYPE(&item)) g_value_unset(&item);
        gst_iterator_free(it);

        bool armed = false;
        if (parser && dvBin && shvcFound == 1 && res == GST_ITERATOR_DONE) {
            auto* spec = g_object_class_find_property(G_OBJECT_GET_CLASS(dvBin), "shvc-layer");
            gulong probeId = 0;
            GstPad* sinkPad = nullptr;
            if (spec && G_PARAM_SPEC_VALUE_TYPE(spec) == G_TYPE_STRING &&
                (spec->flags & G_PARAM_WRITABLE) && readGstStringProp(dvBin, spec) == "none" &&
                FelH265Relay::install(parser, dvBin, probeId, sinkPad)) {
                g_object_set(G_OBJECT(dvBin), "shvc-layer", "el", nullptr);
                armed = (readGstStringProp(dvBin, spec) == "el");
                if (!armed) gst_pad_remove_probe(sinkPad, probeId);
                gst_object_unref(sinkPad);
                if (armed) {
                    g_signal_connect(pipeline, "deep-element-added",
                                     G_CALLBACK(onFelDeepElementAdded), nullptr);
                }
            }
        }
        if (dvBin) gst_object_unref(dvBin);
        if (parser) gst_object_unref(parser);
        std::fprintf(stderr, "silo-player: fel arm=%d shvcFound=%u\n", int(armed), shvcFound);
        return armed;
    } catch (...) {
        return false;
    }
}

// Monotonic milliseconds for the ordered startup trace: the same clock the
// callback records use, so feed and callback facts share one timeline.
int64_t monotonicNowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

CallbackEvent callbackEvent(int type) {
    switch (type) {
        case PF_EVENT_TYPE_FRAMEREADY: return CallbackEvent::FrameReady;
        case PF_EVENT_TYPE_STR_STATE_UPDATE__LOADCOMPLETED: return CallbackEvent::LoadCompleted;
        case PF_EVENT_TYPE_STR_STATE_UPDATE__UNLOADCOMPLETED: return CallbackEvent::UnloadCompleted;
        case PF_EVENT_TYPE_STR_STATE_UPDATE__ENDOFSTREAM: return CallbackEvent::EndOfStream;
        case PF_EVENT_TYPE_STR_STATE_UPDATE__PLAYING: return CallbackEvent::Playing;
        case PF_EVENT_TYPE_STR_STATE_UPDATE__PAUSED: return CallbackEvent::Paused;
        case PF_EVENT_TYPE_STR_BUFFERFULL: return CallbackEvent::BufferFull;
        case PF_EVENT_TYPE_DROPPED_FRAME: return CallbackEvent::DroppedFrame;
        case PF_EVENT_TYPE_INT_ERROR: return CallbackEvent::IntError;
        case PF_EVENT_TYPE_STR_ERROR: return CallbackEvent::StrError;
        default: return CallbackEvent::Other;
    }
}

const char* callbackEventName(int type) {
    switch (callbackEvent(type)) {
        case CallbackEvent::FrameReady: return "FRAMEREADY";
        case CallbackEvent::LoadCompleted: return "LOADCOMPLETED";
        case CallbackEvent::UnloadCompleted: return "UNLOADCOMPLETED";
        case CallbackEvent::EndOfStream: return "ENDOFSTREAM";
        case CallbackEvent::Playing: return "PLAYING";
        case CallbackEvent::Paused: return "PAUSED";
        case CallbackEvent::BufferFull: return "BUFFERFULL";
        case CallbackEvent::DroppedFrame: return "DROPPED_FRAME";
        case CallbackEvent::IntError: return "INT_ERROR";
        case CallbackEvent::StrError: return "STR_ERROR";
        case CallbackEvent::Other: return "OTHER";
    }
    return "OTHER";
}

const char* rawEventName(int type) {
    switch (type) {
        case PF_EVENT_TYPE_STR_VIDEO_INFO: return "VIDEO_INFO";
        case PF_EVENT_TYPE_STR_VIDEO_TRACK_INFO: return "VIDEO_TRACK_INFO";
        case PF_EVENT_TYPE_STR_AUDIO_INFO: return "AUDIO_INFO";
        case PF_EVENT_TYPE_STR_AUDIO_TRACK_INFO: return "AUDIO_TRACK_INFO";
        case PF_EVENT_TYPE_STR_SUBT_TRACK_INFO: return "SUBT_TRACK_INFO";
        case PF_EVENT_TYPE_STR_BUFF_EVENT: return "BUFF_EVENT";
        case PF_EVENT_TYPE_STR_SOURCE_INFO: return "SOURCE_INFO";
        case PF_EVENT_TYPE_INT_NUM_AUDIO_TRACK: return "NUM_AUDIO_TRACK";
        case PF_EVENT_TYPE_STR_RESOURCE_INFO: return "RESOURCE_INFO";
        case PF_EVENT_TYPE_INT_NEED_DATA: return "NEED_DATA";
        case PF_EVENT_TYPE_INT_ENOUGH_DATA: return "ENOUGH_DATA";
        case PF_EVENT_TYPE_INT_BUFFERLOW: return "BUFFERLOW_INT";
        case PF_EVENT_TYPE_STR_BUFFERLOW: return "BUFFERLOW_STR";
        case PF_EVENT_TYPE_STR_BUFFERFULL: return "BUFFERFULL";
        case PF_EVENT_TYPE_INT_ERROR: return "INT_ERROR";
        case PF_EVENT_TYPE_STR_ERROR: return "STR_ERROR";
        case PF_EVENT_TYPE_STR_STATE_UPDATE__LOADCOMPLETED: return "LOADCOMPLETED";
        case PF_EVENT_TYPE_STR_STATE_UPDATE__UNLOADCOMPLETED: return "UNLOADCOMPLETED";
        case PF_EVENT_TYPE_STR_STATE_UPDATE__PLAYING: return "PLAYING";
        case PF_EVENT_TYPE_STR_STATE_UPDATE__PAUSED: return "PAUSED";
        case PF_EVENT_TYPE_STR_STATE_UPDATE__ENDOFSTREAM: return "ENDOFSTREAM";
        case PF_EVENT_TYPE_STR_STATE_UPDATE__TRACKSELECTED: return "TRACKSELECTED";
        case PF_EVENT_TYPE_STR_STATE_UPDATE__SEEKDONE: return "SEEKDONE";
        default: return nullptr;
    }
}

class StarfishPipeline final : public PipelineAdapter {
public:
    ~StarfishPipeline() override {
        {
            const auto api = pinApi();
            if (api) {
                std::string err;
                (void)unload(300, err);
            }
        }
        // Callbacks dereference this adapter: stop new entries, then wait for
        // the ones already running (one may be blocked in Play()/setHdrInfo).
        callbackRegistry_.gate()->disable();
        callbackRegistry_.gate()->drain();
        // Destroy the API OUTSIDE mutex_ and BEFORE reclaiming registrations:
        // its destructor can invoke a callback synchronously, and that
        // callback still reads its registration's gate. Reclaiming first would
        // free the registration memory underneath it (and holding mutex_ here
        // would deadlock that callback).
        {
            std::shared_ptr<StarfishMediaAPIs> api;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                api = std::move(api_);
            }
            api.reset();
        }
        // A successful final unload proves only the registration it completed
        // on: earlier timed-out registrations stay owned until their own proof
        // arrives. Unproven ones move to the process-wide retained registry so
        // a late trampoline only ever touches a live registration and its
        // disabled gate, never freed memory.
        callbackRegistry_.reclaimProven();
        callbackRegistry_.abandonUnproven();
    }

    // The TV libraries throw C++ exceptions across the ABI (observed:
    // std::out_of_range "No such node (args)" -> SIGABRT). Never let one
    // escape into the app: convert to recorded errors. Callable WITHOUT
    // mutex_ held; records under lock on failure. callbackContext is 0 for
    // main-thread calls; a callback passes its Load registration so a retired
    // callback's exception cannot update the current load's statistics.
    template <typename F>
    bool guarded(F&& fn, const char* what, uint64_t callbackContext = 0) {
        try {
            return fn();
        } catch (const std::exception& e) {
            const std::string msg = std::string(what) + " threw: " + e.what();
            std::fprintf(stderr, "silo-player: %s\n", msg.c_str());
            platform::crash::logError("starfish_exception", msg);
            recordError(msg, callbackContext);
            return false;
        } catch (...) {
            const std::string msg = std::string(what) + " threw unknown exception";
            std::fprintf(stderr, "silo-player: %s\n", msg.c_str());
            platform::crash::logError("starfish_exception", msg);
            recordError(msg, callbackContext);
            return false;
        }
    }

    void recordError(const std::string& raw, uint64_t callbackContext = 0) {
        platform::crash::logError("starfish_error", raw);
        std::lock_guard<std::mutex> lock(mutex_);
        if (callbackContext != 0) {
            (void)recordCallbackErrorIfCurrent(stats_, eos_, callbackContext, raw);
            return;
        }
        const std::string msg = sanitizeUtf8(raw, 512);
        stats_.lastError = msg;
        if (stats_.firstError.empty()) stats_.firstError = msg;
        stats_.errors++;
    }

    // mutex_ held: publish the EOS bookkeeping counters.
    void syncEosStats() { publishEosStats(stats_, eos_); }

    bool load(const LoadSpec& spec, std::string& error) override {
        platform::crash::breadcrumb("sf:load");
        uint64_t loadContext = 0;
        std::shared_ptr<StarfishMediaAPIs> retired;
        {
            // Reset BEFORE Load: a synchronous LOADCOMPLETED callback may
            // set readiness during the call; resetting after would erase it.
            std::lock_guard<std::mutex> lock(mutex_);
            // A reload must not inherit readiness: the previous unload may have
            // timed out, and its late UNLOADCOMPLETED is now rejected by the
            // context gate, so nothing else would clear it.
            stats_.loaded = false;
            stats_.playingObserved = false;
            stats_.hasPresentationPts = false;
            stats_.presentationPtsNs = -1;
            stats_.hasLastFedVideoPts = false;
            stats_.lastFedVideoPtsNs = 0;
            playOk_ = false;
            playFailed_ = false;
            stats_.startupFailed = false;
            stats_.playAccepted = false;
            // The replaced pipeline's transport permission is not this Load's:
            // closed until this load's own Play is accepted.
            onTransportTeardown(stats_);
            stats_.unloading = false;
            stats_.setupFailed = false;
            // A new Load has reserved no Play; start() submits the signalling
            // call after this unless the load transaction carried it.
            stats_.playRequests = 0;
            stats_.playDuplicates = 0;
            stats_.resumeAccepted = false;
            stats_.playCalls = 0;
            stats_.initialPlayPending = false;
            stats_.startup.clear();
            stats_.startupEvents.clear();
            stats_.felProbeLoad.clear();
            stats_.felProbeActive.clear();
            stats_.dvFelState = "off";
            stats_.dvFelReason.clear();
            stats_.dvFelUnits = 0;
            stats_.dvFelEnhanced = 0;
            stats_.dvFelFallbackUnits = 0;
            stats_.audioBufferTotalBytes = -1;
            stats_.audioBufferUsedBytes = -1;
            stats_.generation++;
            // Audio may not be fed before this load's video setup applies, and
            // the barrier belongs to the generation this Load creates.
            setVideoSetupGate(stats_, spec.videoCodec.empty() ? VideoSetupGate::NotRequired
                                                              : VideoSetupGate::Pending);
            // The required HDR declaration is established BEFORE the Load ABI:
            // an inline LOADCOMPLETED can arrive from inside Load() and must
            // not admit Play before the adapter knows signalling is required.
            declareHdrBeforeLoad(stats_, pendingHdr_, spec.hdrInfoJson);
            publishFeedReadiness(stats_);
            loadContext = stats_.generation;
            // New load generation: no pending or settled EOS may survive.
            // reset() keeps cumulative evidence and fences a callback still in
            // flight from the prior generation. (Unload, unlike load, keeps
            // the settled evidence.)
            eos_.reset(stats_.generation);
            eos_.setCallbackContext(loadContext);
            syncEosStats();
            // A fresh Load arms a fresh teardown for the pipeline it installs.
            teardown_.onLoad();
            // Retire the previous pipeline only after the new context is
            // current: its late callbacks are then rejected by the gate.
            retired = std::move(api_);
        }
        // Release the previous pipeline OUTSIDE the lock: its teardown may
        // invoke a callback synchronously, and onEvent takes mutex_.
        earcBypass_.reset();
        syncEarcStats();
        retired.reset();
        auto api = std::make_shared<StarfishMediaAPIs>();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            api_ = api;
        }
        bool notifyOk = false;
        guarded([&] { notifyOk = api->notifyForeground(); return notifyOk; }, "notifyForeground");
        if (!notifyOk) std::fprintf(stderr, "silo-player: notifyForeground failed\n");
        // Kodi parity (:710): per-codec adaptive caps from firmware query.
        LoadSpec spec2 = spec;
        {
            int32_t mw = 0, mh = 0, mf = 0;
            bool ok = false;
            guarded([&] { ok = smp::util::getMaxVideoResolution(spec.videoCodec, &mw, &mh, &mf); return ok; },
                    "getMaxVideoResolution");
            std::lock_guard<std::mutex> lock(mutex_);
            stats_.maxResOk = ok;
            stats_.maxResWidth = mw;
            stats_.maxResHeight = mh;
            stats_.maxResFps = mf;
            if (ok && mw > 0 && mh > 0 && mf > 0) {
                spec2.maxWidth = mw;
                spec2.maxHeight = mh;
                spec2.maxFrameRate = mf;
            }
        }
        const std::string payload = buildLoadPayload(spec2);
        // One callback registration per Load, kept alive until its own
        // teardown is proven: a callback from an older Load may still arrive
        // and must be identifiable as stale instead of settling the current
        // request.
        auto callbackToken = callbackRegistry_.add(loadContext, this);
        auto trampoline = [](int type, int64_t numValue, const char* strValue, void* data) {
            // Acquire shared ownership through the synchronized registry lookup
            // BEFORE dereferencing: a concurrent late teardown may erase this
            // registration, and the raw pointer would then be dangling. The
            // context is a never-reused token, so a delayed callback from an
            // older Load cannot acquire a newer registration by address reuse.
            const auto registration = CallbackRegistry::acquire(
                reinterpret_cast<CallbackRegistry::Token>(data));
            if (!registration) return;
            // Keep the gate alive locally: a retained registration may
            // outlive the adapter, and leave() must complete on a live gate.
            const std::shared_ptr<CallbackGate> gate = registration->gate;
            // Proof belongs to the registration, not to the EosTracker's
            // current context: a late UNLOADCOMPLETED from an earlier
            // timed-out load still proves that load's teardown even though
            // dispatch rejects it as stale.
            const bool unloadCompleted = callbackEvent(type) == CallbackEvent::UnloadCompleted;
            // The gate lives outside the adapter: it can be checked even while
            // the adapter is being destroyed, and drain() keeps the adapter
            // alive until this callback leaves.
            if (!gate->enter()) {
                // Adapter gone or going: dispatch nothing, but process the late
                // teardown proof before rejecting so its retained registration
                // is reclaimed instead of leaking.
                CallbackRegistry::onDisabledCallback(*registration, unloadCompleted);
                return;
            }
            try {
                if (unloadCompleted) CallbackRegistry::proveTeardown(*registration);
                static_cast<StarfishPipeline*>(registration->owner)
                    ->onEvent(type, numValue, strValue, registration->generation);
            } catch (...) {
                // Never unwind into the firmware ABI.
            }
            gate->leave();
        };
        bool loadOk = false;
        guarded([&] { loadOk = api->Load(payload.c_str(), trampoline, reinterpret_cast<void*>(callbackToken)); return loadOk; }, "Load");
        if (!loadOk) {
            error = "Starfish Load failed (payload follows in log)";
            recordError(error);
            std::fprintf(stderr, "silo-player: Load payload: %s\n", payload.c_str());
            // Destroy the API outside mutex_ (its destructor may call back).
            std::shared_ptr<StarfishMediaAPIs> failed;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                failed = std::move(api_);
            }
            failed.reset();
            api.reset(); // drop this load's pin too, outside the lock
            return false;
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stats_.loads++;
            stats_.lastEvent = "load-sent";
        }
        // Kodi parity (MediaPipelineWebOS.cpp :1171-1208): after
        // LOADCOMPLETED the first video feed sends setTimeToDecode(pt) +
        // segmentEvent before the packet. H264/HEVC tolerate its absence;
        // VP9/AV1 produced zero frames without it.
        pendingStart_ = true;
        seek_.onLoad(); // a new Load has no pending seek fence
        pendingSeg_ = false;
        felSession_.reset();
        if (dvFelEnvEnabled() && spec.videoCodec == "H265" && spec.dolbyProfile == 7 &&
            spec.dolbyElPresent && !spec.dolbyDualTrack && !spec.dolbyEncrypted &&
            spec.width == 3840 && spec.height == 2160) {
            DvFelSession::Config cfg;
            cfg.fpsRate = spec.fpsRate;
            cfg.fpsScale = spec.fpsScale;
            cfg.webos26 = detectWebOs26Decoder();
            felSession_ = std::make_unique<DvFelSession>(cfg);
            syncFelStats();
            std::fprintf(stderr, "silo-player: fel session initialized state=%s webos26=%d fps=%d/%d\n",
                         felSession_->stateName(), int(cfg.webos26), cfg.fpsRate, cfg.fpsScale);
        }
        if (spec.earcBypass) {
            earcBypass_ = std::make_unique<EarcAudioBypass>(spec.immersiveAtmos);
            syncEarcStats();
            std::fprintf(stderr, "silo-player: eARC TrueHD bypass initialized atmos=%d\n",
                         int(spec.immersiveAtmos));
        }
        return true;
    }

    FeedResult feed(const Packet& packet) override {
        auto api = pinApi();
        if (!api) {
            recordError("feed before load");
            std::lock_guard<std::mutex> lock(mutex_);
            stats_.feedErrors++;
            return FeedResult::Error;
        }
        {
            // Feed admission is the adapter's one readiness fact: this Load's
            // Play was ACCEPTED and the transport permits data. A PLAYING
            // callback is observation and never authorizes a feed -- firmware
            // that reports it only after elementary data is submitted would
            // otherwise deadlock startup. A refused Play or a rejected setup is
            // terminal for this Load.
            std::lock_guard<std::mutex> lock(mutex_);
            if (stats_.startupFailed || stats_.setupFailed) return FeedResult::Error;
            if (!stats_.feedReady) return FeedResult::BufferFull;
        }
        if (packet.kind == StreamKind::Audio) {
            // Kodi parity (MediaPipelineWebOS.cpp:1098): never feed negative
            // priming audio PTS packets to Starfish.
            if (packet.feedPtsNs() < 0) return FeedResult::Ok;
            // Dependent audio waits for the video segment setup: the scheduler
            // can offer audio while video is absent or backed off, and audio fed
            // before setTimeToDecode -> sendSegmentEvent applied would start a
            // segment the decoder has no timing for.
            FeedResult admission = FeedResult::Ok;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                admission = audioFeedAdmission(stats_);
                if (admission != FeedResult::Ok) {
                    // Retained, not refused: the head is the same packet on the
                    // next attempt.
                    stats_.feedBufferFull++;
                    stats_.lastEvent = "audio-awaiting-video-setup";
                }
            }
            if (admission != FeedResult::Ok) return admission;
            if (earcBypass_) {
                tryAttachEarc(api.get());
                const FeedResult r = earcBypass_->addPacket(packet);
                bool videoStarted = false;
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    videoStarted = stats_.frameReady > 0;
                }
                if (videoStarted) earcBypass_->onVideoStarted();
                if (r == FeedResult::Ok) {
                    std::lock_guard<std::mutex> lock(mutex_);
                    stats_.feedOk++;
                    stats_.fedAudioPackets++;
                    stats_.fedAudioBytes += packet.size();
                    stats_.lastFedAudioPtsNs = packet.feedPtsNs();
                    stats_.hasLastFedAudioPts = true;
                } else if (r == FeedResult::BufferFull) {
                    std::lock_guard<std::mutex> lock(mutex_);
                    stats_.feedBufferFull++;
                } else {
                    std::lock_guard<std::mutex> lock(mutex_);
                    stats_.feedErrors++;
                }
                syncEarcStats();
                return r;
            }
        }
        if (packet.kind == StreamKind::Video && earcBypass_) {
            tryAttachEarc(api.get());
            earcBypass_->sync();
            bool videoStarted = false;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                videoStarted = stats_.frameReady > 0;
            }
            if (videoStarted) earcBypass_->onVideoStarted();
            syncEarcStats();
        }
        if (packet.kind == StreamKind::Video && felSession_) {
            // Drain any units already converted from a prior packet before
            // consuming the new input packet so BufferFull never drops or
            // duplicates an SHVC unit.
            while (felSession_->hasPending()) {
                const FeedResult r = feedSinglePacket(api.get(), felSession_->frontPending());
                if (r != FeedResult::Ok) return r;
                felSession_->popPending();
            }
            felSession_->pushVideo(packet, [&] { return armStarfishFelPipeline(api.get()); });
            syncFelStats();
            while (felSession_->hasPending()) {
                const FeedResult r = feedSinglePacket(api.get(), felSession_->frontPending());
                if (r == FeedResult::BufferFull) {
                    // Input packet was already consumed into felSession_; keep
                    // remaining SHVC units queued for the next feed() tick.
                    return FeedResult::Ok;
                }
                if (r != FeedResult::Ok) return r;
                felSession_->popPending();
            }
            return FeedResult::Ok;
        }
        return feedSinglePacket(api.get(), packet);
    }

    FeedResult feedSinglePacket(StarfishMediaAPIs* api, const Packet& packet) {
        const bool video = packet.kind == StreamKind::Video;
        if (video) {
            const SeekSetup::Action action = seek_.onVideoFeed();
            SetupOutcome setup = SetupOutcome::Applied;
            if (action == SeekSetup::Action::ApplySequence) {
                setup = applySeekSequence(api, packet.feedPtsNs());
            } else if (action == SeekSetup::Action::RetrySegment) {
                setup = retryPendingSegmentEvent(api);
            } else if (pendingSeg_) {
                setup = retryPendingSegmentEvent(api);
            } else if (pendingStart_) {
                bool loaded = false;
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    loaded = stats_.loaded;
                }
                if (loaded) { // Kodi runs this from the LOADCOMPLETED state
                    pendingStart_ = false;
                    setup = applyStartSequence(api, packet.feedPtsNs());
                }
            }
            // No packet reaches a pipeline whose decode-time/segment setup did
            // not apply: a deferred one retains it, a rejected one ends the
            // attempt instead of feeding into an unprepared decoder.
            const FeedResult admission = feedAdmission(setup);
            if (admission != FeedResult::Ok) {
                if (admission == FeedResult::Error) {
                    std::lock_guard<std::mutex> lock(mutex_);
                    stats_.setupFailed = true;
                    stats_.feedErrors++;
                    publishFeedReadiness(stats_);
                }
                return admission;
            }
        }
        {
            // Stamped BEFORE the ABI: a Feed that never returns must still be
            // visible as an attempt without a response.
            std::lock_guard<std::mutex> lock(mutex_);
            if (stats_.startup.firstFeedPending(video, false))
                stats_.startup.recordFirstFeed(
                    monotonicNowMs(), stats_.generation, video, false,
                    "pts=" + std::to_string((long long)packet.feedPtsNs()));
        }
        const std::string payload = buildFeedPayload(packet);
        std::string result;
        guarded([&] { result = api->Feed(payload.c_str()); return true; }, "Feed");
        const FeedResult reply = classifyFeedResponse(result);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (stats_.startup.firstFeedResponsePending(video))
                stats_.startup.recordFirstFeedResponse(monotonicNowMs(), stats_.generation, video,
                                                       result);
        }
        if (reply == FeedResult::BufferFull) {
            std::lock_guard<std::mutex> lock(mutex_);
            stats_.feedBufferFull++;
            stats_.lastEvent = "feed-buffer-full";
            return FeedResult::BufferFull;
        }
        if (reply == FeedResult::Ok) {
            bool sampleAudioBuf = false;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                stats_.feedOk++;
                if (packet.kind == StreamKind::Video) {
                    stats_.fedVideoPackets++;
                    stats_.fedVideoBytes += packet.size();
                    const int64_t fedPts = packet.feedPtsNs();
                    if (!stats_.hasLastFedVideoPts || fedPts > stats_.lastFedVideoPtsNs)
                        stats_.lastFedVideoPtsNs = fedPts;
                    stats_.hasLastFedVideoPts = true;
                }
                if (packet.kind == StreamKind::Audio) {
                    stats_.fedAudioPackets++;
                    stats_.fedAudioBytes += packet.size();
                    stats_.lastFedAudioPtsNs = packet.feedPtsNs();
                    stats_.hasLastFedAudioPts = true;
                    sampleAudioBuf =
                        (stats_.fedAudioPackets == 1) || (stats_.fedAudioPackets % 32 == 0);
                }
                if (stats_.startup.firstFeedPending(video, true))
                    stats_.startup.recordFirstFeed(
                        monotonicNowMs(), stats_.generation, video, true,
                        "pts=" + std::to_string((long long)packet.feedPtsNs()));
            }
            if (sampleAudioBuf) {
                int total = -1, used = -1;
                bool ok = false;
                guarded([&] { ok = api->getAudioBufferSize(total, used); return ok; },
                        "getAudioBufferSize");
                if (ok) {
                    std::lock_guard<std::mutex> lock2(mutex_);
                    stats_.audioBufferTotalBytes = total;
                    stats_.audioBufferUsedBytes = used;
                }
            }
            bool needActiveProbe = false;
            const uint64_t targetProbePacket =
                (felSession_ && felSession_->state() == DvFelSession::State::Armed) ? 60u : 15u;
            {
                std::lock_guard<std::mutex> lock2(mutex_);
                needActiveProbe = (packet.kind == StreamKind::Video &&
                                   stats_.fedVideoPackets == targetProbePacket &&
                                   stats_.felProbeActive.empty());
            }
            if (needActiveProbe) {
                std::string probed = probeGStreamerTopology(api, "active");
                std::fprintf(stderr, "silo-player: fel-probe %s\n", probed.c_str());
                std::lock_guard<std::mutex> lock2(mutex_);
                stats_.felProbeActive = std::move(probed);
            }
            return FeedResult::Ok;
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stats_.feedErrors++;
        }
        // An unrecognized status is an error, never an accepted packet: it is
        // recorded through the error statistics (errors/firstError) so a
        // firmware reply nobody understands cannot look like progress.
        recordError("feed result: " + result);
        std::fprintf(stderr, "silo-player: Feed error result=%s kind=%d pts=%lld\n",
                     result.c_str(), (int)packet.kind, (long long)packet.feedPtsNs());
        return FeedResult::Error;
    }

    // Single-invocation, idempotent teardown (UnloadLifecycle): one Unload ABI
    // call per Load, success only from an observed UNLOADCOMPLETED.
    bool unload(int timeoutMs, std::string& error) override {
        if (earcBypass_) {
            earcBypass_->shutdown();
            earcBypass_.reset();
            syncEarcStats();
        }
        auto api = pinApi();
        // No pipeline instance exists: nothing was installed and nothing can be
        // torn down. api_ is only released by a Load, which arms a fresh
        // teardown, so no teardown can be pending here either.
        if (!api) return true;
        UnloadLifecycle::Action action = UnloadLifecycle::Action::Pending;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            action = teardown_.begin();
            if (action == UnloadLifecycle::Action::InvokeAbi) {
                // Teardown started: no feed is admitted from here on.
                stats_.unloading = true;
                publishFeedReadiness(stats_);
                stats_.startup.record(monotonicNowMs(), stats_.generation, "unloadRequested");
            }
        }
        // A repeat after an observed teardown is success without an ABI call,
        // which is what keeps a destructor after an explicit unload from
        // tearing the pipeline down twice.
        if (action == UnloadLifecycle::Action::AlreadyComplete) return true;
        if (action == UnloadLifecycle::Action::Pending) {
            error = "unload pending: an earlier Unload never reported UNLOADCOMPLETED";
            recordError(error);
            return false;
        }
        bool ok = false;
        guarded([&] { ok = api->Unload(); return ok; }, "Unload");
        bool refused = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (ok) {
                // Count the ABI call that was made, even when the firmware
                // already delivered UNLOADCOMPLETED from inside it.
                stats_.unloads++;
                teardown_.onAwaitingCompletion();
            } else if (!teardown_.complete()) {
                teardown_.onAbiRefused();
                refused = true;
            }
            // The firmware may deliver UNLOADCOMPLETED from inside Unload():
            // that completion is the teardown proof and outvotes the call's
            // return value.
            if (teardown_.complete()) return true;
        }
        if (refused) {
            error = "Starfish Unload failed";
            recordError(error);
            return false;
        }
        std::unique_lock<std::mutex> lock(mutex_);
        const bool done = cv_.wait_for(lock, std::chrono::milliseconds(timeoutMs),
                                       [&] { return teardown_.complete(); });
        if (!done) teardown_.onTimeout();
        lock.unlock();
        if (done) return true;
        error = "timeout waiting for UNLOADCOMPLETED";
        recordError(error);
        return false;
    }

    bool flush() override {
        auto api = pinApi();
        if (!api) return false;
        // Close the presentation fence BEFORE the ABI call: a callback racing
        // the flush must not republish the old segment. It stays closed
        // through the demux seek and until the seek sequence is confirmed.
        seek_.onFlush();
        bool ok = false;
        guarded([&] { ok = api->flush(); return ok; }, "flush");
        if (!ok) recordError("flush failed");
        // A flush invalidates any deferred startup/seek dispatch and any
        // pending EOS: the seek path re-arms explicitly after this call.
        pendingStart_ = false;
        pendingSeg_ = false;
        if (felSession_) {
            felSession_->onFlush();
            syncFelStats();
        }
        if (earcBypass_) {
            earcBypass_->flush();
            syncEarcStats();
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            // The seek re-arms the segment setup: a startup setup refusal does
            // not survive it.
            stats_.setupFailed = false;
            publishFeedReadiness(stats_);
            // A flush starts a new segment generation: fence every older
            // EOS callback so it cannot settle a request made after this.
            stats_.generation++;
            // The new segment owes its own video setup: the decision the segment
            // it left made can no longer admit dependent audio.
            rearmVideoSetupGate(stats_);
            // The published presentation belongs to the old segment: the
            // pipeline keeps it until the next FRAMEREADY, so a late sample
            // would otherwise look fresh after the seek.
            stats_.hasPresentationPts = false;
            stats_.presentationPtsNs = -1;
            stats_.hasLastFedVideoPts = false;
            stats_.lastFedVideoPtsNs = 0;
            eos_.reset(stats_.generation);
            syncEosStats();
        }
        return ok;
    }

    bool play() override {
        auto api = pinApi();
        if (!api) return false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stats_.playCalls++;
            stats_.startup.record(monotonicNowMs(), stats_.generation, "playCall", "resume");
        }
        bool ok = false;
        guarded([&] { ok = api->Play(); return ok; }, "Play");
        if (ok && earcBypass_) {
            earcBypass_->setPlaying(true);
            syncEarcStats();
        }
        std::lock_guard<std::mutex> lock(mutex_);
        // A paused transport reopens ONLY through an accepted resume Play.
        onResumePlayReturn(stats_, ok);
        stats_.startup.record(monotonicNowMs(), stats_.generation, "playReturn",
                             ok ? "resume ok" : "resume refused");
        return ok;
    }

    bool pause() override {
        auto api = pinApi();
        if (!api) return false;
        bool ok = false;
        guarded([&] { ok = api->Pause(); return ok; }, "Pause");
        if (!ok) return false;
        if (earcBypass_) {
            earcBypass_->setPlaying(false);
            syncEarcStats();
        }
        std::lock_guard<std::mutex> lock(mutex_);
        // A paused pipeline takes no elementary data.
        onTransportPause(stats_);
        stats_.startup.record(monotonicNowMs(), stats_.generation, "pauseAccepted");
        return true;
    }

    bool pushEos() override {
        auto api = pinApi();
        if (!api) return false;
        if (felSession_) {
            felSession_->onDrain();
            syncFelStats();
            int retries = 0;
            while (felSession_->hasPending() && retries < 100) {
                const FeedResult r = feedSinglePacket(api.get(), felSession_->frontPending());
                if (r == FeedResult::Ok) {
                    felSession_->popPending();
                    retries = 0;
                } else if (r == FeedResult::BufferFull) {
                    ++retries;
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                } else {
                    break;
                }
            }
        }
        // Reserve the request BEFORE entering the ABI: the firmware may call
        // back synchronously from inside pushEOS(), and that completion must
        // settle this request, not a later one. A callback with no pending
        // request (late prior segment, duplicate) is rejected by EosTracker.
        uint64_t requestId = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            requestId = eos_.request();
            // Count only real ABI dispatches: a fence refusal returns before
            // the firmware call and must not consume the caller's retries.
            if (requestId != 0) stats_.eosAbiCalls++;
            syncEosStats();
            if (requestId == 0) stats_.lastEvent = "eos-rearm-blocked";
        }
        // Quiescence before rearming: a callback from the prior generation may
        // still arrive and the event carries no request id to attribute it.
        if (requestId == 0) return false;
        bool ok = false;
        guarded([&] { ok = api->pushEOS(); return ok; }, "pushEOS");
        if (!ok) {
            std::lock_guard<std::mutex> lock(mutex_);
            // A synchronous completion during the call wins over a false
            // return: the pipeline demonstrably saw this EOS.
            if (eos_.completed() == requestId && eos_.pending() == 0) return true;
            eos_.cancel(requestId);
            syncEosStats();
            stats_.lastError = "pushEOS failed";
            if (stats_.firstError.empty()) stats_.firstError = stats_.lastError;
            return false;
        }
        return true;
    }

    bool changeAudioCodec(const std::string& codecName, const std::string& optInfoJson) override {
        auto api = pinApi();
        if (!api) return false;
        using Fn = bool (StarfishMediaAPIs::*)(const std::string&, const std::string&);
        // ARM EABI member-function pointer = {code address, this-adjust}.
        // dlsym returns a 4-byte address on ARM32: copying it as if it were
        // the whole 8-byte member pointer read past the variable (garbage
        // adjust word). Build both words explicitly instead.
        struct Mfp { uintptr_t code; uintptr_t adjust; };
        static_assert(sizeof(Mfp) == sizeof(Fn), "ARM32 member pointer is 2 words");
        static Fn fn = [] {
            void* p = dlsym(RTLD_DEFAULT,
                "_ZN17StarfishMediaAPIs16changeAudioCodecERKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEES7_");
            if (!p) return Fn(nullptr);
            Mfp m{reinterpret_cast<uintptr_t>(p), 0};
            Fn f;
            std::memcpy(&f, &m, sizeof(f));
            return f;
        }();
        if (!fn) {
            recordError("changeAudioCodec symbol missing on this firmware");
            return false;
        }
        bool ok = false;
        guarded([&] { ok = (api.get()->*fn)(codecName, optInfoJson); return ok; }, "changeAudioCodec");
        return ok;
    }

    bool setTimeToDecode(int64_t ptsNs) override {
        auto api = pinApi();
        if (!api) return false;
        const std::string payload = buildSetTimeToDecodePayload(ptsNs);
        bool ok = false;
        guarded([&] { ok = api->setTimeToDecode(payload.c_str()); return ok; }, "setTimeToDecode");
        return ok;
    }

    bool sendSegmentEvent() override {
        const auto api = pinApi();
        return trySendSegmentEvent(api.get()) == SegResult::Ok;
    }

    // True when accepted: sent immediately (already loaded) or stored
    // as pending and fired from the LOADCOMPLETED callback.
    bool setHdrInfo(const std::string& payloadJson) override {
        bool loaded = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            loaded = stats_.loaded;
            if (!loaded) {
                pendingHdr_ = payloadJson;
                // Stored, not accepted: the firmware call happens on
                // LOADCOMPLETED and can still be refused.
                stats_.hdrState = HdrSignalling::Pending;
                stats_.lastEvent = "hdrInfo-deferred";
            }
        }
        if (!loaded) {
            std::fprintf(stderr, "silo-player: setHdrInfo deferred until LOADCOMPLETED\n");
            return true;
        }
        const auto api = pinApi();
        return fireHdrPayload(api.get(), payloadJson);
    }

    void armSeek() override { seek_.arm(); }

    PipelineStats stats() const override {
        std::lock_guard<std::mutex> lock(mutex_);
        return stats_;
    }

private:
    enum class SegResult { Ok, NullPipeline, Failed };

    // Pin the current API for the duration of an unlocked ABI call. load()
    // replaces api_ under mutex_, but a pinned copy keeps the object alive
    // until the call (or callback) completes: no raw pointer survives a
    // possible replacement.
    std::shared_ptr<StarfishMediaAPIs> pinApi() {
        std::lock_guard<std::mutex> lock(mutex_);
        return api_;
    }

    // Pin the API only while the callback's Load registration is current: an
    // old callback must not drive the pipeline a reload installed. The pin and
    // the context check happen under the same lock, so a reload cannot slip
    // between them.
    std::shared_ptr<StarfishMediaAPIs> pinCurrentApi(uint64_t callbackContext) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!eos_.acceptsContext(callbackContext)) return nullptr;
        return api_;
    }

    // Distinct failure reasons (null api/player/pipeline vs exception)
    // to stderr + stats. NullPipeline is deferrable (retry on next
    // video feed once LOADCOMPLETED was seen); other failures are final.
    SegResult trySendSegmentEvent(StarfishMediaAPIs* api) {
        auto finish = [&](SegResult r, const std::string& reason) {
            if (r == SegResult::Ok) return r;
            const std::string msg = "sendSegmentEvent failed: " + reason;
            std::fprintf(stderr, "silo-player: %s\n", msg.c_str());
            if (r == SegResult::NullPipeline) {
                std::lock_guard<std::mutex> lock(mutex_);
                stats_.lastError = msg + " (deferred)";
            } else {
                recordError(msg);
            }
            return r;
        };
        if (!api) return finish(SegResult::NullPipeline, "api null");
        if (!api->player) return finish(SegResult::NullPipeline, "player null (api->player null)");
        try {
            auto* player = static_cast<mediapipeline::CustomPlayer*>(api->player.get());
            auto pipelinePtr = player->getPipeline();
            if (!pipelinePtr) return finish(SegResult::NullPipeline, "getPipeline() null");
            auto* pipeline = static_cast<mediapipeline::CustomPipeline*>(pipelinePtr.get());
            pipeline->sendSegmentEvent();
            return SegResult::Ok;
        } catch (const std::exception& e) {
            return finish(SegResult::Failed, std::string("threw: ") + e.what());
        } catch (...) {
            return finish(SegResult::Failed, "threw unknown exception");
        }
    }

    SetupOutcome retryPendingSegmentEvent(StarfishMediaAPIs* api) {
        bool loaded = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            loaded = stats_.loaded;
        }
        if (!loaded) return SetupOutcome::Deferred; // still waiting for LOADCOMPLETED
        // Retry the decode-time setup too when it failed: the deferred
        // sequence is only applied when BOTH operations succeed.
        if (!pendingSegTtdOk_) pendingSegTtdOk_ = applyTimeToDecode(api, pendingSegPts_);
        const SegResult r = trySendSegmentEvent(api);
        const SetupOutcome outcome =
            classifySetup(pendingSegTtdOk_, r == SegResult::Ok, r == SegResult::NullPipeline);
        if (outcome == SetupOutcome::Deferred) {
            // Still owed for this generation: dependent audio keeps waiting.
            std::lock_guard<std::mutex> lock(mutex_);
            setVideoSetupGate(stats_, VideoSetupGate::Pending);
            return outcome;
        }
        pendingSeg_ = false;
        if (!pendingSegIsStart_)
            seek_.onRetryResult(pendingSegTtdOk_, r == SegResult::Ok);
        std::lock_guard<std::mutex> lock(mutex_);
        if (outcome == SetupOutcome::Applied) {
            // The decoder setup applied (startup or seek): dependent audio may
            // follow it.
            setVideoSetupGate(stats_, VideoSetupGate::Applied);
            publishFeedReadiness(stats_);
            // A deferred STARTUP segment is not a seek: keep the counters
            // honest about which sequence actually completed.
            if (pendingSegIsStart_) {
                stats_.startSegmentAccepted++;
                stats_.lastEvent = "start-applied";
                stats_.startup.record(monotonicNowMs(), stats_.generation, "startSequenceRetry",
                                     "applied");
            } else if (pendingSegTtdOk_) {
                stats_.seekOkCount++;
                stats_.lastEvent = "seek-applied";
            } else {
                stats_.lastError = "setTimeToDecode failed on seek retry";
                if (stats_.firstError.empty()) stats_.firstError = stats_.lastError;
                stats_.lastEvent = "seek-decode-failed";
            }
            std::fprintf(stderr, "silo-player: sendSegmentEvent deferred retry ok pts=%lld start=%d\n",
                         (long long)pendingSegPts_, (int)pendingSegIsStart_);
        } else {
            // Startup and seek share this deferred retry.
            if (pendingSegIsStart_) {
                stats_.setupFailed = true;
                setVideoSetupGate(stats_, VideoSetupGate::Failed);
                publishFeedReadiness(stats_);
                stats_.startup.record(monotonicNowMs(), stats_.generation, "startSequenceRetry",
                                     "failed");
            }
            stats_.lastError = pendingSegTtdOk_ ? "sendSegmentEvent failed on setup retry"
                                                : "setTimeToDecode failed on setup retry";
            if (stats_.firstError.empty()) stats_.firstError = stats_.lastError;
            stats_.lastEvent = "setup-retry-failed";
        }
        return outcome;
    }

    bool fireHdrPayload(StarfishMediaAPIs* api, const std::string& payload) {
        if (!api) {
            std::lock_guard<std::mutex> lock(mutex_);
            pendingHdr_ = payload;
            stats_.hdrState = HdrSignalling::Pending;
            stats_.lastError = "setHdrInfo failed: api null (deferred)";
            return false;
        }
        bool ok = false;
        guarded([&] { ok = api->setHdrInfo(payload.c_str()); return ok; }, "setHdrInfo");
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stats_.hdrInfoSent++;
            if (ok) {
                stats_.hdrInfoOk++;
                stats_.hdrState = HdrSignalling::Accepted;
                stats_.lastEvent = "hdrInfo-ok";
            } else {
                stats_.hdrState = HdrSignalling::Failed;
                stats_.lastError = "setHdrInfo failed";
            }
        }
        std::fprintf(stderr, "silo-player: setHdrInfo sent ok=%d\n", (int)ok);
        return ok;
    }

    // setTimeToDecode(pt) -> <webOS 11 fallback setContentInfo.
    bool applyTimeToDecode(StarfishMediaAPIs* api, int64_t ptsNs) {
        bool ttd = setTimeToDecode(ptsNs);
        if (!ttd) {
            bool fb = false;
            // The fallback needs the same player guard as the segment helper:
            // a null api/player must be a recorded failure, never a deref.
            if (!api || !api->player) {
                std::fprintf(stderr, "silo-player: setContentInfoFallback skipped: %s null\n",
                             !api ? "api" : "api->player");
                return false;
            }
            fb = guarded([&] {
                auto* player = static_cast<mediapipeline::CustomPlayer*>(api->player.get());
                if (!player) {
                    std::fprintf(stderr, "silo-player: setContentInfoFallback player null\n");
                    return false;
                }
                auto pipelinePtr = player->getPipeline();
                if (!pipelinePtr) {
                    std::fprintf(stderr, "silo-player: setContentInfoFallback getPipeline() null\n");
                    return false;
                }
                auto* pipeline = static_cast<mediapipeline::CustomPipeline*>(pipelinePtr.get());
                MEDIA_CUSTOM_CONTENT_INFO_T info{};
                pipeline->loadSpi_getInfo(&info);
                info.ptsToDecode = ptsNs;
                pipeline->setContentInfo(MEDIA_CUSTOM_SRC_TYPE_ES, &info);
                return true;
            }, "setContentInfoFallback");
            ttd = fb;
        }
        return ttd;
    }

    // Kodi first-feed path (:1171): no flush, ttd + segment event. Only a
    // fully applied sequence starts the segment: an accepted segment event
    // with a failed decode-time setup is not a started segment.
    SetupOutcome applyStartSequence(StarfishMediaAPIs* api, int64_t ptsNs) {
        {
            std::string probed = probeGStreamerTopology(api, "pre-feed");
            std::fprintf(stderr, "silo-player: fel-probe %s\n", probed.c_str());
            std::lock_guard<std::mutex> lock(mutex_);
            stats_.felProbeLoad = std::move(probed);
        }
        const bool ttd = applyTimeToDecode(api, ptsNs);
        const SegResult seg = trySendSegmentEvent(api);
        const SetupOutcome outcome =
            classifySetup(ttd, seg == SegResult::Ok, seg == SegResult::NullPipeline);
        std::lock_guard<std::mutex> lock(mutex_);
        stats_.startup.record(monotonicNowMs(), stats_.generation, "setTimeToDecode",
                             ttd ? "ok" : "failed");
        stats_.startup.record(monotonicNowMs(), stats_.generation, "sendSegmentEvent",
                             seg == SegResult::Ok ? "ok"
                             : seg == SegResult::NullPipeline ? "deferred"
                                                              : "failed");
        if (outcome == SetupOutcome::Applied) {
            stats_.startSegmentAccepted++;
            // The video segment setup applied: dependent audio may follow.
            setVideoSetupGate(stats_, VideoSetupGate::Applied);
            publishFeedReadiness(stats_);
            stats_.lastEvent = "start-applied";
        } else if (outcome == SetupOutcome::Deferred) {
            pendingSeg_ = true;
            pendingSegTtdOk_ = ttd;
            pendingSegPts_ = ptsNs;
            pendingSegIsStart_ = true;
            setVideoSetupGate(stats_, VideoSetupGate::Pending);
            stats_.lastEvent = "start-deferred";
        } else {
            stats_.setupFailed = true;
            setVideoSetupGate(stats_, VideoSetupGate::Failed);
            publishFeedReadiness(stats_);
            stats_.lastError = ttd ? "sendSegmentEvent failed during startup"
                                   : "setTimeToDecode failed during startup";
            if (stats_.firstError.empty()) stats_.firstError = stats_.lastError;
            stats_.lastEvent = "start-setup-failed";
        }
        return outcome;
    }

    // Kodi order (contract §3): setTimeToDecode(packetPts) -> <11
    // fallback setContentInfo -> sendSegmentEvent, all before feeding
    // the first post-flush video packet. If getPipeline() is null at
    // seek time, the segment event is deferred and retried on the
    // next video feed (see retryPendingSegmentEvent).
    SetupOutcome applySeekSequence(StarfishMediaAPIs* api, int64_t ptsNs) {
        const bool ttd = applyTimeToDecode(api, ptsNs);
        const SegResult seg = trySendSegmentEvent(api);
        seek_.onSequenceResult(ttd, seg == SegResult::Ok, seg == SegResult::NullPipeline);
        const SetupOutcome outcome =
            classifySetup(ttd, seg == SegResult::Ok, seg == SegResult::NullPipeline);
        std::lock_guard<std::mutex> lock(mutex_);
        stats_.seeksApplied++;
        // A seek applies the same decoder setup the first feed needs, so the
        // audio barrier follows its outcome too: applied admits dependent
        // audio, pending keeps it waiting, failed refuses it.
        if (outcome == SetupOutcome::Applied) {
            setVideoSetupGate(stats_, VideoSetupGate::Applied);
        } else if (outcome == SetupOutcome::Deferred) {
            setVideoSetupGate(stats_, VideoSetupGate::Pending);
        } else {
            setVideoSetupGate(stats_, VideoSetupGate::Failed);
        }
        publishFeedReadiness(stats_);
        if (seg == SegResult::Ok) {
            if (ttd) {
                stats_.seekOkCount++;
                stats_.lastEvent = "seek-applied";
            } else {
                // The fence stays closed: the decode-time setup did not land.
                stats_.lastError = "setTimeToDecode failed during seek";
                if (stats_.firstError.empty()) stats_.firstError = stats_.lastError;
                stats_.lastEvent = "seek-decode-failed";
            }
        } else if (seg == SegResult::NullPipeline) {
            pendingSeg_ = true;
            pendingSegTtdOk_ = ttd;
            pendingSegPts_ = ptsNs;
            pendingSegIsStart_ = false;
            stats_.lastEvent = "seek-deferred";
        } else {
            // The fence stays closed: a failed segment event is not a landing.
            stats_.lastError = "sendSegmentEvent failed during seek";
            if (stats_.firstError.empty()) stats_.firstError = stats_.lastError;
            stats_.lastEvent = "seek-segment-failed";
        }
        return outcome;
    }

    void onEvent(int type, int64_t numValue, const char* strValue, uint64_t callbackContext) {
        // Firmware text is untrusted and may be truncated mid-sequence: it
        // must never reach the JSON serializer as invalid UTF-8.
        const std::string str = sanitizeUtf8(strValue ? strValue : "", 160);
        const CallbackEvent event = callbackEvent(type);
        const int64_t nowMs = monotonicNowMs();
        CallbackDispatch dispatch(CallbackDispatch::State{
            mutex_, stats_, eos_, seek_, frameGap_, eventSeq_, playOk_, playFailed_, pendingHdr_});
        const CallbackDispatch::Actions actions =
            dispatch.onEvent(callbackContext, event, type, callbackEventName(type), numValue, str, nowMs);
        if (actions.stale) return;
        if (event == CallbackEvent::UnloadCompleted) {
            // Teardown proof for this Load's registration (a stale one returned
            // above): the unload() caller is released by the notify below.
            std::lock_guard<std::mutex> lock(mutex_);
            teardown_.onCompletionObserved();
        }
        if (const char* named = rawEventName(type)) {
            std::lock_guard<std::mutex> lock(mutex_);
            if (stats_.startupEvents.size() < 24) {
                PipelineEvent pe;
                pe.seq = eventSeq_;
                pe.timestampMs = nowMs;
                pe.generation = stats_.generation;
                pe.type = named;
                pe.numValue = numValue;
                pe.text = str;
                stats_.startupEvents.push_back(std::move(pe));
            }
        }
        if (event == CallbackEvent::IntError || event == CallbackEvent::StrError) {
            std::fprintf(stderr, "silo-player: %s num=%lld str=%s\n",
                         event == CallbackEvent::IntError ? "INT_ERROR" : "STR_ERROR",
                         (long long)numValue, str.c_str());
        }
        if (!actions.wantHdr.empty()) {
            const auto api = pinCurrentApi(callbackContext);
            bool ok = false;
            if (api) {
                guarded([&] { ok = api->setHdrInfo(actions.wantHdr.c_str()); return ok; },
                        "setHdrInfo", callbackContext);
            }
            // The callback may have blocked while a newer Load registered:
            // commitHdr re-checks the context under the lock before touching
            // the newer load's state.
            if (dispatch.commitHdr(callbackContext, actions.wantHdr, api != nullptr, ok)) {
                std::fprintf(stderr, "silo-player: setHdrInfo %s ok=%d\n",
                             api ? "sent" : "deferred", (int)ok);
            }
        }
        // The deferred HDR dispatch above ran first: Play is admitted only once
        // the signalling call was accepted, never while it is pending or after
        // it was refused. A reservation whose HDR resolution was deferred keeps
        // it, so this callback (a duplicate LOADCOMPLETED) dispatches that Play
        // instead of the attempt silently losing its only one. A PLAYING
        // callback that arrived inside Play() cannot authorize anything here.
        if (dispatch.admitPlay(callbackContext)) {
            const auto api = pinCurrentApi(callbackContext);
            if (!api) {
                // No pipeline is pinned for this registration: hand the
                // reservation back rather than consuming it undispatched.
                dispatch.deferPlay(callbackContext);
            } else {
                dispatch.beginPlay(callbackContext);
                bool ok = false;
                guarded([&] { ok = api->Play(); return ok; }, "Play", callbackContext);
                dispatch.commitPlay(callbackContext, ok);
            }
        }
        if (actions.notify) cv_.notify_all();
    }

    void syncFelStats() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!felSession_) {
            stats_.dvFelState = "off";
            stats_.dvFelReason.clear();
            stats_.dvFelUnits = 0;
            stats_.dvFelEnhanced = 0;
            stats_.dvFelFallbackUnits = 0;
            return;
        }
        stats_.dvFelState = felSession_->stateName();
        stats_.dvFelReason = felSession_->reason();
        stats_.dvFelUnits = felSession_->unitsProduced();
        stats_.dvFelEnhanced = felSession_->enhancedUnits();
        stats_.dvFelFallbackUnits = felSession_->fallbackUnits();
    }

    void tryAttachEarc(StarfishMediaAPIs* api) {
        if (!earcBypass_ || earcBypass_->isAttached() || !api || !api->player) return;
        const char* mediaId = api->getMediaID();
        if (!mediaId || !*mediaId) return;
        try {
            auto* player = static_cast<mediapipeline::CustomPlayer*>(api->player.get());
            auto pipelinePtr = player->getPipeline();
            if (!pipelinePtr) return;
            auto* cp = static_cast<mediapipeline::CustomPipeline*>(pipelinePtr.get());
            int off = -1, pat = -1;
            GstElement* videoSink = nullptr;
            GstElement* gstPipe = findStarfishGstPipeline(cp, off, pat, &videoSink);
            if (gstPipe && videoSink) {
                earcBypass_->attach(gstPipe, videoSink, mediaId);
                syncEarcStats();
            }
        } catch (...) {
            // Never unwind from firmware pipeline inspection.
        }
    }

    void syncEarcStats() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!earcBypass_) {
            stats_.earcState = "off";
            stats_.earcReason.clear();
            stats_.earcBuffers = 0;
            stats_.earcConverterUid = 0;
            stats_.earcMixed = true;
            return;
        }
        const EarcBypassStats es = earcBypass_->stats();
        stats_.earcState = es.state;
        stats_.earcReason = es.reason;
        stats_.earcBuffers = es.buffersPushed;
        stats_.earcConverterUid = es.converterUid;
        stats_.earcMixed = es.isMixed;
    }

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    PipelineStats stats_;
    std::shared_ptr<StarfishMediaAPIs> api_; // guarded by mutex_
    std::unique_ptr<DvFelSession> felSession_; // feed/control thread only
    std::unique_ptr<EarcAudioBypass> earcBypass_; // feed/control thread only
    bool pendingStart_ = false; // main-thread only (feed path)
    SeekSetup seek_;        // post-flush fence, shared with the callback thread
    bool pendingSeg_ = false; // main-thread only (feed path)
    bool pendingSegTtdOk_ = false;
    bool pendingSegIsStart_ = false;
    bool playOk_ = false;     // guarded by mutex_
    bool playFailed_ = false; // guarded by mutex_
    int64_t pendingSegPts_ = 0;
    std::string pendingHdr_; // guarded by mutex_
    EosTracker eos_;        // guarded by mutex_
    UnloadLifecycle teardown_; // guarded by mutex_
    // Per-Load callback registrations and their shared entry gate. The gate is
    // consulted by every trampoline before it touches this adapter, and an
    // unproven registration keeps it alive after the adapter is destroyed.
    CallbackRegistry callbackRegistry_;
    CallbackGap frameGap_;  // guarded by mutex_
    uint64_t eventSeq_ = 0;  // guarded by mutex_
};

} // namespace

std::unique_ptr<PipelineAdapter> makeStarfishPipeline() {
    return std::make_unique<StarfishPipeline>();
}

} // namespace player

#endif // TARGET_WEBOS
