#include "player/dv_fel_session.hpp"

#include <cstdlib>
#include <cstring>

extern "C" {
#include "felshvc/felshvc.h"
}

namespace player {
namespace {

// Dual-layer HEVC EOS NAL units (type 36 = 0x48 >> 1, nuh_layer_id 0 and 1).
// Required by LG's hardware decoder after a flush while in 2-layer SHVC mode
// (matches felshvc.h and Kodi FelProbe.inc).
constexpr uint8_t kDualLayerEosNal[] = {
    0x00, 0x00, 0x00, 0x01, 0x48, 0x01,
    0x00, 0x00, 0x00, 0x01, 0x48, 0x09,
};

size_t findStartCode(const uint8_t* data, size_t size, size_t from, size_t& scLen) {
    for (size_t i = from; i + 2 < size; ++i) {
        if (data[i] == 0x00 && data[i + 1] == 0x00) {
            if (data[i + 2] == 0x01) {
                scLen = 3;
                return i;
            }
            if (i + 3 < size && data[i + 2] == 0x00 && data[i + 3] == 0x01) {
                scLen = 4;
                return i;
            }
        }
    }
    scLen = 0;
    return size;
}

} // namespace

std::vector<uint8_t> extractHevcAnnexBParamSets(const uint8_t* data, size_t size) {
    std::vector<uint8_t> out;
    if (!data || size < 5) return out;
    size_t scLen = 0;
    size_t pos = findStartCode(data, size, 0, scLen);
    while (pos < size) {
        const size_t nalStart = pos + scLen;
        size_t nextScLen = 0;
        const size_t nextPos = findStartCode(data, size, nalStart, nextScLen);
        if (nalStart + 2 <= nextPos) {
            const uint8_t nalType = (data[nalStart] >> 1) & 0x3Fu;
            if (nalType == 32 || nalType == 33 || nalType == 34) {
                out.push_back(0x00);
                out.push_back(0x00);
                out.push_back(0x00);
                out.push_back(0x01);
                out.insert(out.end(), data + nalStart, data + nextPos);
            }
        }
        pos = nextPos;
        scLen = nextScLen;
    }
    return out;
}

DvFelSession::DvFelSession(const Config& cfg) {
    // length_size = 0 selects Annex-B framing, matching Silo's AnnexBConverter.
    ctx_ = felshvc_new(0);
    if (!ctx_) {
        state_ = State::Fallback;
        reason_ = "felshvc_new returned null";
        return;
    }
    felshvc_set_buffers(ctx_, kDecoderBuffers);
    felshvc_set_webos26(ctx_, cfg.webos26);
    if (cfg.fpsRate > 0 && cfg.fpsScale > 0) {
        felshvc_set_rate(ctx_, static_cast<uint32_t>(cfg.fpsRate),
                         static_cast<uint32_t>(cfg.fpsScale));
    }
}

DvFelSession::~DvFelSession() {
    if (ctx_) {
        felshvc_free(ctx_);
        ctx_ = nullptr;
    }
}

const char* DvFelSession::stateName() const {
    switch (state_) {
        case State::Probing: return "probing";
        case State::Armed: return "active";
        case State::Fallback: return "fallback";
        case State::Failed: return "failed";
    }
    return "off";
}

void DvFelSession::enterFallback(std::string why) {
    state_ = State::Fallback;
    if (reason_.empty()) reason_ = std::move(why);
    if (ctx_) {
        felshvc_free(ctx_);
        ctx_ = nullptr;
    }
    for (Packet& p : startup_) pendingOut_.push_back(std::move(p));
    startup_.clear();
}

void DvFelSession::pushCachedParamSets() {
    if (!ctx_ || cachedParamSets_.empty()) return;
    (void)felshvc_push(ctx_, FELSHVC_BL, cachedParamSets_.data(), cachedParamSets_.size(), -1);
}

void DvFelSession::drainPulledUnits(int streamIndex, bool prependSeekEosIfNeeded) {
    if (!ctx_) return;
    FelShvcUnit u{};
    while (felshvc_pull(ctx_, &u)) {
        if (!u.data || u.size == 0) {
            std::free(u.data);
            continue;
        }
        auto buf = std::make_shared<std::string>();
        if (prependSeekEosIfNeeded && needPostSeekEos_) {
            buf->reserve(sizeof(kDualLayerEosNal) + u.size);
            buf->append(reinterpret_cast<const char*>(kDualLayerEosNal), sizeof(kDualLayerEosNal));
            needPostSeekEos_ = false;
        }
        buf->append(reinterpret_cast<const char*>(u.data), u.size);
        std::free(u.data);

        Packet out;
        out.kind = StreamKind::Video;
        out.streamIndex = streamIndex;
        out.ptsNs = u.pts < 0 ? 0 : u.pts;
        out.dtsNs = out.ptsNs;
        out.hasPts = true;
        out.hasDts = true;
        out.keyFrame = u.key;
        out.data = std::move(buf);
        pendingOut_.push_back(std::move(out));

        ++unitsProduced_;
        if (u.fel) {
            ++enhancedUnits_;
        } else {
            ++fallbackUnits_;
            if (const char* why = felshvc_reason(ctx_); why && *why) reason_ = why;
        }
    }
}

void DvFelSession::pushVideo(const Packet& packet, const std::function<bool()>& armFn) {
    lastStreamIndex_ = packet.streamIndex;
    ++inputPackets_;

    if (state_ == State::Fallback) {
        pendingOut_.push_back(packet);
        return;
    }
    if (state_ == State::Failed || !ctx_) return;
    if (!packet.data || packet.data->empty()) return;

    const auto* bytes = reinterpret_cast<const uint8_t*>(packet.data->data());
    const size_t size = packet.data->size();
    if (cachedParamSets_.empty()) {
        cachedParamSets_ = extractHevcAnnexBParamSets(bytes, size);
    }

    if (state_ == State::Probing) {
        startup_.push_back(packet);
        const FelShvcResult rc =
            felshvc_push(ctx_, FELSHVC_BL, bytes, size, packet.feedPtsNs());
        if (rc != FELSHVC_OK) {
            const char* why = felshvc_reason(ctx_);
            enterFallback((why && *why) ? std::string(why) : "felshvc_push failed during probe");
            return;
        }
        FelShvcUnit first{};
        if (!felshvc_pull(ctx_, &first)) {
            if (++probingCount_ > kMaxStartupPackets) {
                enterFallback("probe exceeded startup packet budget");
            }
            return;
        }
        if (!first.fel) {
            const char* why = felshvc_reason(ctx_);
            std::free(first.data);
            enterFallback((why && *why) ? std::string(why) : "stream is not FEL (e.g. MEL)");
            return;
        }
        const bool armedOk = armFn ? armFn() : true;
        if (!armedOk) {
            std::free(first.data);
            enterFallback("SHVC pipeline activation failed");
            return;
        }
        state_ = State::Armed;
        reason_.clear();
        startup_.clear();
        probingCount_ = 0;

        // Enqueue the first unit we already pulled, then any remaining ready units.
        if (first.data && first.size > 0) {
            auto buf = std::make_shared<std::string>(reinterpret_cast<const char*>(first.data),
                                                     first.size);
            Packet out;
            out.kind = StreamKind::Video;
            out.streamIndex = packet.streamIndex;
            out.ptsNs = first.pts < 0 ? 0 : first.pts;
            out.dtsNs = out.ptsNs;
            out.hasPts = true;
            out.hasDts = true;
            out.keyFrame = first.key;
            out.data = std::move(buf);
            pendingOut_.push_back(std::move(out));
            ++unitsProduced_;
            ++enhancedUnits_;
        }
        std::free(first.data);
        drainPulledUnits(packet.streamIndex, false);
        return;
    }

    // Armed: push directly to felshvc and queue all newly produced SHVC AUs.
    const FelShvcResult rc = felshvc_push(ctx_, FELSHVC_BL, bytes, size, packet.feedPtsNs());
    drainPulledUnits(packet.streamIndex, true);
    if (rc == FELSHVC_OK) return;

    const char* why = felshvc_reason(ctx_);
    reason_ = (why && *why) ? std::string(why) : "felshvc_push error";
    if (rc == FELSHVC_BAD_DATA) {
        // Recoverable per felshvc.h: flush and continue at the next keyframe,
        // prepending dual-layer EOS before the next unit.
        felshvc_flush(ctx_);
        needPostSeekEos_ = true;
        pushCachedParamSets();
        return;
    }
    // FELSHVC_UNSUPPORTED / FELSHVC_NO_MEMORY: drain remaining units and stop.
    (void)felshvc_drain(ctx_);
    drainPulledUnits(packet.streamIndex, true);
    state_ = State::Failed;
}

void DvFelSession::onFlush() {
    pendingOut_.clear();
    startup_.clear();
    probingCount_ = 0;
    if (state_ == State::Armed && ctx_) {
        felshvc_flush(ctx_);
        if (unitsProduced_ > 0) needPostSeekEos_ = true;
        pushCachedParamSets();
    } else if (state_ == State::Probing && ctx_) {
        felshvc_flush(ctx_);
        pushCachedParamSets();
    }
}

void DvFelSession::onDrain() {
    if (state_ == State::Probing) {
        enterFallback("EOS before FEL armed");
        return;
    }
    if (state_ == State::Armed && ctx_) {
        (void)felshvc_drain(ctx_);
        drainPulledUnits(lastStreamIndex_, true);
    }
}

} // namespace player
